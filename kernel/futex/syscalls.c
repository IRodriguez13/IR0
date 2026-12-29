/**
 * IR0 Kernel — Core system software
 * Copyright (C) 2026  Iván Rodriguez
 *
 * This file is part of the IR0 Operating System.
 * Distributed under the terms of the GNU General Public License v3.0.
 * See the LICENSE file in the project root for full license information.
 *
 * File: syscalls.c
 * Description: futex(2), set_robust_list(2) and get_robust_list(2), and the
 *              robust-list walk at exit (Linux kernel/futex/syscalls.c and
 *              core.c exit_robust_list()).
 */

/* SPDX-License-Identifier: GPL-3.0-only */

#include <kernel/process/process_syscalls.h>
#include <ir0/clock_wait.h>
#include <ir0/compat.h>
#include <ir0/copy_user.h>
#include <ir0/futex.h>
#include <ir0/pid_namespace.h>
#include <ir0/time_user.h>

/* Linux ROBUST_LIST_LIMIT: bounds the walk of a corrupt or cyclic list. */
#define ROBUST_LIST_LIMIT 2048

/* Robust futex list (set_robust_list / get_robust_list / exit walk). */
struct robust_list
{
	struct robust_list *next;
};

struct robust_list_head
{
	struct robust_list list;
	long futex_offset;
	struct robust_list *list_op_pending;
};

int64_t sys_set_robust_list(struct robust_list_head *head, size_t len)
{
	if (!process_get_current())
		return -ESRCH;

	if (in_compat_syscall())
	{
		if (len != sizeof(struct compat_robust_list_head))
			return -EINVAL;
		process_get_current()->compat_robust_list =
			(uint32_t)(uintptr_t)head;
		return 0;
	}
	if (len != sizeof(struct robust_list_head))
		return -EINVAL;

	if (head && process_get_current()->mode == USER_MODE)
	{
		if (!access_ok(head, sizeof(struct robust_list_head)))
			return -EFAULT;
	}

	process_get_current()->robust_list = head;
	return 0;
}

int64_t sys_get_robust_list(int pid, struct robust_list_head **head_ptr,
			    size_t *len_ptr)
{
	process_t *target = process_get_current();
	struct robust_list_head *head;
	size_t len = sizeof(struct robust_list_head);
	uint32_t compat_len = sizeof(struct compat_robust_list_head);

	if (!process_get_current())
		return -ESRCH;
	if (pid != 0 && pid != (int)process_get_current()->task.pid)
		return -ESRCH;
	if (!head_ptr || !len_ptr)
		return -EFAULT;

	/* Linux get_robust_list(): the length is written first. */
	if (in_compat_syscall())
	{
		if (copy_to_user(len_ptr, &compat_len, sizeof(compat_len)) != 0 ||
		    copy_to_user(head_ptr, &target->compat_robust_list,
				 sizeof(target->compat_robust_list)) != 0)
			return -EFAULT;
		return 0;
	}
	head = target->robust_list;
	if (copy_to_user(len_ptr, &len, sizeof(len)) != 0)
		return -EFAULT;
	if (copy_to_user(head_ptr, &head, sizeof(head)) != 0)
		return -EFAULT;
	return 0;
}

/*
 * Linux handle_futex_death(): the dying owner @tid still holds the word
 * at @uaddr. Mark it FUTEX_OWNER_DIED, keep FUTEX_WAITERS and wake one
 * waiter if there are any. A pending op on a word nobody owns yet (0)
 * still wakes one waiter, as the owner may have died between the
 * unlock and the wake.
 */
static void robust_futex_death(process_t *p, address_space_root_t root,
			       uintptr_t uaddr, uint32_t tid, int pending)
{
	uint32_t uval;
	uint32_t mval;

	if (uaddr & (sizeof(uint32_t) - 1))
		return;
	if (copy_from_user_mm(root, uaddr, &uval, sizeof(uval)) != 0)
		return;
	if (pending && uval == 0)
	{
		(void)ir0_futex_wake(p, (int *)uaddr, IR0_FUTEX_SHARED, 1,
				     FUTEX_BITSET_MATCH_ANY);
		return;
	}
	if ((uval & FUTEX_TID_MASK) != tid)
		return;
	mval = (uval & FUTEX_WAITERS) | FUTEX_OWNER_DIED;
	if (copy_to_user_mm(root, uaddr, &mval, sizeof(mval)) != 0)
		return;
	if (uval & FUTEX_WAITERS)
		(void)ir0_futex_wake(p, (int *)uaddr, IR0_FUTEX_SHARED, 1,
				     FUTEX_BITSET_MATCH_ANY);
}

/* Entry pointers carry the PI flag in bit 0 (PI futexes are not supported). */
static uintptr_t robust_entry(uintptr_t ptr)
{
	return ptr & ~(uintptr_t)1;
}

/* A pointer at @from in the memory of @root, of 4 bytes if @compat. */
static int robust_fetch(address_space_root_t root, uintptr_t from, int compat,
			uintptr_t *ptr)
{
	*ptr = 0;
	return copy_from_user_mm(root, from, ptr,
				 compat ? sizeof(compat_uptr_t) : sizeof(*ptr));
}

/* The head at @from of either ABI. */
static int robust_fetch_head(address_space_root_t root, uintptr_t from,
			     int compat, struct robust_list_head *kh)
{
	struct compat_robust_list_head ch;

	if (!compat)
		return copy_from_user_mm(root, from, kh, sizeof(*kh));
	if (copy_from_user_mm(root, from, &ch, sizeof(ch)) != 0)
		return -EFAULT;
	kh->list.next = compat_ptr(ch.next);
	kh->futex_offset = ch.futex_offset;
	kh->list_op_pending = compat_ptr(ch.list_op_pending);
	return 0;
}

/* The lock of @entry; an address of 32 bits wraps in them. */
static uintptr_t robust_futex(uintptr_t entry, long offset, int compat)
{
	return compat ? (uint32_t)(entry + (uintptr_t)offset)
		      : entry + (uintptr_t)offset;
}

/* Linux exit_robust_list() and compat_exit_robust_list(). */
static void robust_list_walk(process_t *p, uintptr_t head, int compat)
{
	const address_space_root_t root = process_pgd(p);
	/* The locks hold what gettid(2) told the program. */
	const uint32_t tid = (uint32_t)task_pid_vnr(p);
	struct robust_list_head kh;
	uintptr_t entry;
	uintptr_t pending;
	uintptr_t next;
	int limit = ROBUST_LIST_LIMIT;

	if (robust_fetch_head(root, head, compat, &kh) != 0)
		return;
	entry = robust_entry((uintptr_t)kh.list.next);
	pending = robust_entry((uintptr_t)kh.list_op_pending);
	while (entry != head)
	{
		if (robust_fetch(root, entry, compat, &next) != 0)
			return;
		if (entry != pending)
			robust_futex_death(p, root,
					   robust_futex(entry, kh.futex_offset,
							compat), tid, 0);
		entry = robust_entry(next);
		if (--limit == 0)
			break;
	}
	if (pending)
		robust_futex_death(p, root,
				   robust_futex(pending, kh.futex_offset,
						compat), tid, 1);
}

/*
 * process_exit_robust_list - Linux futex_cleanup(): every robust futex that
 * @p still holds gets FUTEX_OWNER_DIED and one waiter woken; the
 * list_op_pending entry is handled last. All reads and writes go through
 * @p's address space, so @p need not be current.
 */
void process_exit_robust_list(process_t *p)
{
	uintptr_t head;
	uintptr_t compat_head;

	if (!p)
		return;
	head = (uintptr_t)p->robust_list;
	compat_head = p->compat_robust_list;
	p->robust_list = NULL;
	p->compat_robust_list = 0;
	if (p->mode != USER_MODE)
		return;
	if (head)
		robust_list_walk(p, head, 0);
	if (compat_head)
		robust_list_walk(p, compat_head, 1);
}

/*
 * The wait @wait. A signal without a handler does not end it: it goes on from
 * here until the same deadline, if the word still has the value.
 */
static int64_t futex_wait(const struct restart_block *wait)
{
	int ret = ir0_futex_wait(process_get_current(), wait->futex.uaddr,
				 wait->futex.val, wait->futex.flags,
				 wait->futex.bitset, wait->deadline);

	return ret == -ERESTARTNOHAND ? set_restart_block(wait) : ret;
}

/*
 * futex(2) (Linux do_futex()). FUTEX_PRIVATE_FLAG keys the word by
 * address space only; FUTEX_CLOCK_REALTIME puts a WAIT_BITSET deadline on
 * CLOCK_REALTIME and is ENOSYS with the non-wait ops. FUTEX_WAIT takes a
 * relative timeout, FUTEX_WAIT_BITSET an absolute one. REQUEUE and
 * CMP_REQUEUE take nr_requeue in the timeout slot, WAKE_OP the wakes of
 * the second word. The PI ops are ENOSYS.
 */
int64_t sys_futex(int *uaddr, int op, int val, const struct timespec *timeout,
		  int *uaddr2, int val3)
{
	unsigned int flags = (op & FUTEX_PRIVATE_FLAG) ? 0 : IR0_FUTEX_SHARED;
	int cmd = op & FUTEX_CMD_MASK;
	uint32_t bitset = FUTEX_BITSET_MATCH_ANY;
	struct restart_block wait = {
		.fn = futex_wait,
		.deadline = IR0_FUTEX_NO_TIMEOUT,
		.futex = { .uaddr = uaddr, .val = val, .flags = flags },
	};
	struct timespec ts;
	int ret;

	if (!process_get_current())
		return -ESRCH;

	switch (cmd)
	{
	case FUTEX_WAIT_BITSET:
		bitset = (uint32_t)val3;
		/* fallthrough */
	case FUTEX_WAIT:
		if (timeout)
		{
			if (get_timespec64(&ts, timeout) != 0)
				return -EFAULT;
			ret = ir0_clock_deadline_ns(
				&ts, cmd == FUTEX_WAIT_BITSET,
				(op & FUTEX_CLOCK_REALTIME) != 0,
				&wait.deadline);
			if (ret)
				return ret;
		}
		wait.futex.bitset = bitset;
		return futex_wait(&wait);
	case FUTEX_WAKE_BITSET:
		bitset = (uint32_t)val3;
		/* fallthrough */
	case FUTEX_WAKE:
		if (op & FUTEX_CLOCK_REALTIME)
			return -ENOSYS;
		return ir0_futex_wake(process_get_current(), uaddr, flags, val,
				      bitset);
	case FUTEX_WAKE_OP:
		if (op & FUTEX_CLOCK_REALTIME)
			return -ENOSYS;
		return ir0_futex_wake_op(process_get_current(), uaddr, uaddr2,
					 flags, val, (int)(uintptr_t)timeout,
					 (uint32_t)val3);
	case FUTEX_REQUEUE:
	case FUTEX_CMP_REQUEUE:
		if (op & FUTEX_CLOCK_REALTIME)
			return -ENOSYS;
		return ir0_futex_requeue(process_get_current(), uaddr, uaddr2, flags,
					 val, (int)(uintptr_t)timeout,
					 cmd == FUTEX_CMP_REQUEUE ? &val3 :
								    NULL);
	default:
		return -ENOSYS;
	}
}
