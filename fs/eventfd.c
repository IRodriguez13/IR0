/**
 * IR0 Kernel — Core system software
 * Copyright (C) 2026  Iván Rodriguez
 *
 * File: eventfd.c
 * Description: eventfd2 counter fd implementation.
 */

/* SPDX-License-Identifier: GPL-3.0-only */

#include <ir0/eventfd.h>
#include <ir0/errno.h>
#include <ir0/kmem.h>
#include <ir0/refcount.h>
#include <ir0/spinlock.h>
#include <ir0/process.h>
#include <ir0/copy_user.h>
#include <ir0/fcntl.h>
#include <ir0/sched.h>
#include <ir0/wait.h>
#include <stdint.h>
#include <string.h>
#include <ir0/files_struct.h>
#include <ir0/poll.h>

#define EFD_MAGIC 0x45464421u /* EFD! */

/*
 * One counter per eventfd2() call, freed with its last reference (Linux
 * struct eventfd_ctx): the count is bounded by RLIMIT_NOFILE and memory,
 * not by a table.
 */
struct ir0_eventfd
{
	uint32_t magic;
	refcount_t refs;
	ir0_spinlock_t lock;	/* count */
	uint64_t count;
	int semaphore;		/* EFD_SEMAPHORE: a read takes 1 */
	wait_queue_head_t wait;	/* readers and writers that must wait */
};

static int ir0_eventfd_is(const struct ir0_eventfd *e)
{
	return e && e->magic == EFD_MAGIC;
}

void ir0_eventfd_acquire(struct ir0_eventfd *e)
{
	if (e && ir0_eventfd_is(e))
		refcount_inc(&e->refs);
}

void ir0_eventfd_release(struct ir0_eventfd *e)
{
	if (!e || !ir0_eventfd_is(e) || !refcount_dec_and_test(&e->refs))
		return;
	e->magic = 0;
	kfree(e);
}

int ir0_eventfd_poll_readable(const struct ir0_eventfd *e)
{
	return (e && ir0_eventfd_is(e) && e->count > 0) ? 1 : 0;
}

/*
 * The counter peaks at 0xfffffffffffffffe (eventfd(2)): writable while a
 * write of 1 would not block, as Linux eventfd_poll().
 */
int ir0_eventfd_poll_writable(const struct ir0_eventfd *e)
{
	return (e && ir0_eventfd_is(e) && e->count < UINT64_MAX - 1) ? 1 : 0;
}

/* Take the counter, or 1 of it for EFD_SEMAPHORE, into @v. 0 when empty. */
static int eventfd_try_read(struct ir0_eventfd *e, uint64_t *v)
{
	unsigned long flags = ir0_spin_lock_irqsave(&e->lock);

	*v = e->semaphore && e->count ? 1 : e->count;
	e->count -= *v;
	ir0_spin_unlock_irqrestore(&e->lock, flags);
	return *v != 0;
}

/* Add *@v when the counter stays at or below 0xfffffffffffffffe. */
static int eventfd_try_write(struct ir0_eventfd *e, uint64_t *v)
{
	unsigned long flags = ir0_spin_lock_irqsave(&e->lock);
	int fits = UINT64_MAX - e->count > *v;

	if (fits)
		e->count += *v;
	ir0_spin_unlock_irqrestore(&e->lock, flags);
	return fits;
}

/*
 * Run @try until it succeeds: 0, -EAGAIN at once for a nonblocking caller,
 * or -ERESTARTSYS on a signal. The reference keeps @e alive when another
 * thread closes the descriptor during the sleep.
 */
static int eventfd_wait(struct ir0_eventfd *e, int nonblock, uint64_t *v,
			int (*try)(struct ir0_eventfd *e, uint64_t *v))
{
	struct wait_queue_entry entry;
	int ret = 0;

	if (try(e, v))
		return 0;
	if (nonblock)
		return -EAGAIN;
	ir0_eventfd_acquire(e);
	init_waitqueue_entry(&entry, process_get_current());
	add_wait_queue(&e->wait, &entry);
	for (;;)
	{
		set_current_state(PROCESS_BLOCKED);
		if (try(e, v))
			break;
		if (signal_pending(process_get_current()))
		{
			ret = -ERESTARTSYS;
			break;
		}
		schedule();
	}
	__set_current_state(PROCESS_RUNNING);
	remove_wait_queue(&e->wait, &entry);
	process_restore_user_task_segments(process_get_current());
	ir0_eventfd_release(e);
	return ret;
}

/* Linux eventfd_read(): waits while the counter is 0. */
int64_t ir0_eventfd_read(struct ir0_eventfd *e, void *buf, size_t count,
			 int nonblock)
{
	uint64_t v;
	int ret;

	if (!e || !ir0_eventfd_is(e) || !buf)
		return -EINVAL;
	if (count < sizeof(v))
		return -EINVAL;
	ret = eventfd_wait(e, nonblock, &v, eventfd_try_read);
	if (ret != 0)
		return ret;
	wake_up(&e->wait);
	poll_wake_check();
	if (copy_to_user(buf, &v, sizeof(v)) != 0)
		return -EFAULT;
	return (int64_t)sizeof(v);
}

/* Linux eventfd_write(): waits while the value does not fit. */
int64_t ir0_eventfd_write(struct ir0_eventfd *e, const void *buf, size_t count,
			  int nonblock)
{
	uint64_t v;
	int ret;

	if (!e || !ir0_eventfd_is(e) || !buf)
		return -EINVAL;
	if (count < sizeof(v))
		return -EINVAL;
	if (copy_from_user(&v, buf, sizeof(v)) != 0)
		return -EFAULT;
	if (v == UINT64_MAX)
		return -EINVAL;
	ret = eventfd_wait(e, nonblock, &v, eventfd_try_write);
	if (ret != 0)
		return ret;
	wake_up(&e->wait);
	poll_wake_check();
	return (int64_t)sizeof(v);
}

int64_t sys_eventfd2(unsigned int count, int flags)
{
	struct ir0_eventfd *e;
	fd_entry_t *tab;
	int fd;

	if (!process_get_current())
		return -ESRCH;
	if (flags & ~(IR0_EFD_CLOEXEC | IR0_EFD_NONBLOCK | IR0_EFD_SEMAPHORE))
		return -EINVAL;
	e = kmalloc(sizeof(*e));
	if (!e)
		return -ENOMEM;
	e->magic = EFD_MAGIC;
	refcount_set(&e->refs, 1);
	e->lock = (ir0_spinlock_t)IR0_SPINLOCK_INIT(IR0_LOCK_SUBSYS);
	e->count = count;
	init_waitqueue_head(&e->wait);
	e->semaphore = (flags & IR0_EFD_SEMAPHORE) != 0;
	fd = fd_alloc_lowest(3);
	tab = fd >= 0 ? get_process_fd_table() : NULL;
	if (!tab)
	{
		ir0_eventfd_release(e);
		return fd < 0 ? fd : -ESRCH;
	}
	memset(&tab[fd], 0, sizeof(tab[fd]));
	tab[fd].in_use = true;
	tab[fd].is_eventfd = true;
	tab[fd].vfs_file = e;
	tab[fd].flags = O_RDWR;
	if (flags & IR0_EFD_NONBLOCK)
		tab[fd].flags |= O_NONBLOCK;
	if (flags & IR0_EFD_CLOEXEC)
		tab[fd].fd_flags = FD_CLOEXEC;
	fd_slot_note_created(&tab[fd]);
	return fd;
}
