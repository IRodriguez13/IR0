/* SPDX-License-Identifier: GPL-3.0-only */
/**
 * IR0 Kernel — Core system software
 * Copyright (C) 2026  Iván Rodriguez
 *
 * This file is part of the IR0 Operating System.
 * Distributed under the terms of the GNU General Public License v3.0.
 * See the LICENSE file in the project root for full license information.
 *
 * File: seccomp.c
 * Description: Secure computing: strict mode and filters of system calls
 *              (Linux kernel/seccomp.c). The programs, which come from user
 *              space, are checked and run by seccomp_bpf.rs.
 */

#include "seccomp_internal.h"
#include <ir0/seccomp.h>
#include <ir0/capability.h>
#include <ir0/compat.h>
#include <ir0/copy_user.h>
#include <ir0/errno.h>
#include <ir0/fcntl.h>
#include <ir0/file.h>
#include <ir0/kmem.h>
#include <ir0/ktm/klog.h>
#include <ir0/pid_namespace.h>
#include <ir0/poll.h>
#include <ir0/process.h>
#include <ir0/ptrace.h>
#include <ir0/refcount.h>
#include <ir0/signals.h>
#include <ir0/spinlock.h>
#include <ir0/syscall_id.h>
#include <ir0/timekeeping.h>
#include <ir0/user_namespace.h>
#include <linux/audit.h>
#include <linux/capability.h>
#include <linux/filter.h>
#include <linux/ptrace.h>
#include <string.h>

/* Linux MAX_INSNS_PER_PATH: all that one system call may have to run. */
#define MAX_INSNS_PER_PATH ((1U << 18) / sizeof(struct sock_filter))
/* What each filter counts for besides its instructions. */
#define FILTER_PENALTY 4U
/* What only a filter with a listener can do. */
#define SECCOMP_LISTENER_FLAGS                                            \
	(SECCOMP_FILTER_FLAG_WAIT_KILLABLE_RECV |                         \
	 SECCOMP_FILTER_FLAG_RESTART_BEFORE_RECV)
#define SECCOMP_FILTER_FLAGS                                              \
	(SECCOMP_FILTER_FLAG_LOG | SECCOMP_FILTER_FLAG_SPEC_ALLOW |       \
	 SECCOMP_FILTER_FLAG_TSYNC | SECCOMP_FILTER_FLAG_TSYNC_ESRCH |    \
	 SECCOMP_FILTER_FLAG_NEW_LISTENER | SECCOMP_LISTENER_FLAGS)
/* Of the kernel: the task is being killed for a system call. */
#define SECCOMP_MODE_DEAD (SECCOMP_MODE_FILTER + 1)
/* Linux MAX_ERRNO: the largest error of a system call. */
#define SECCOMP_MAX_ERRNO 4095U
/* A program can log at each call: this many lines in each period. */
#define LOG_BURST 10U
#define LOG_PERIOD_NS 5000000000ULL

struct compat_sock_fprog
{
	uint16_t len;
	compat_uptr_t filter;
};

static ir0_spinlock_t log_lock = IR0_SPINLOCK_INIT(IR0_LOCK_SUBSYS_LEAF);
static uint64_t log_period_start;
static unsigned int log_lines;

static void seccomp_filter_free(struct seccomp_filter *filter)
{
	seccomp_prog_free(filter->prog);
	kfree(filter);
}

void put_seccomp_filter(struct seccomp_filter *filter)
{
	while (filter && refcount_dec_and_test(&filter->refs))
	{
		struct seccomp_filter *prev = filter->prev;

		seccomp_filter_free(filter);
		filter = prev;
	}
}

/* One more task has @filter as its last one. */
static void get_filter_user(struct seccomp_filter *filter)
{
	refcount_inc(&filter->refs);
	refcount_inc(&filter->users);
}

/* And one less: a listener that no call will come to any more hears of it. */
static void put_filter_user(struct seccomp_filter *filter)
{
	struct seccomp_filter *f = filter;

	while (f && refcount_dec_and_test(&f->users))
	{
		wake_up_poll(&f->wqh, POLLHUP);
		f = f->prev;
	}
	put_seccomp_filter(filter);
}

void copy_seccomp(process_t *child, const process_t *parent)
{
	child->seccomp = parent->seccomp;
	if (child->seccomp.filter)
		get_filter_user(child->seccomp.filter);
	/* A thread may have set both since the child took its credentials. */
	if (parent->no_new_privs)
		child->no_new_privs = 1;
	child->syscall_work |= parent->syscall_work & SYSCALL_WORK_SECCOMP;
}

void seccomp_filter_release(process_t *p)
{
	uint64_t flags = process_registry_lock();
	struct seccomp_filter *filter = p->seccomp.filter;

	p->seccomp.filter = NULL;
	p->seccomp.released = true;
	process_registry_unlock(flags);
	put_filter_user(filter);
}

/*
 * @p, which may be running, has @filter from its next system call on. It
 * reads them without a lock: the bit it tests comes last, and after it the
 * reader has the barrier that goes with this one. Registry lock held.
 */
static void seccomp_assign(process_t *p, int mode,
			   struct seccomp_filter *filter, int count)
{
	p->seccomp.filter_count = count;
	smp_store_release(&p->seccomp.filter, filter);
	WRITE_ONCE(p->seccomp.mode, mode);
	smp_wmb();
	WRITE_ONCE(p->syscall_work, p->syscall_work | SYSCALL_WORK_SECCOMP);
}

/*
 * The filter @off of @t, the first installed being 0, with a reference (Linux
 * get_nth_filter()). NULL, and -errno in *@err, without it.
 */
static struct seccomp_filter *get_nth_filter(process_t *t, uint64_t off,
					     int *err)
{
	uint64_t flags = process_registry_lock();
	struct seccomp_filter *filter = NULL;
	struct seccomp_filter *f;
	uint64_t count = 0;

	*err = t->seccomp.mode == SECCOMP_MODE_FILTER ? -ENOENT : -EINVAL;
	if (t->seccomp.mode == SECCOMP_MODE_FILTER)
		filter = t->seccomp.filter;
	for (f = filter; f; f = f->prev)
		count++;
	if (off >= count)
		filter = NULL;
	for (; filter && count > off + 1; count--)
		filter = filter->prev;
	if (filter)
		refcount_inc(&filter->refs);
	process_registry_unlock(flags);
	return filter;
}

/* Who may see the filters of others: root, that has none itself. */
static bool may_get_filters(void)
{
	return capable(CAP_SYS_ADMIN) && process_get_current()->seccomp.mode ==
						 SECCOMP_MODE_DISABLED;
}

int64_t seccomp_get_filter(process_t *t, uint64_t off, void *uinsns)
{
	struct seccomp_filter *filter;
	int ret = 0;

	if (!may_get_filters())
		return -EACCES;
	filter = get_nth_filter(t, off, &ret);
	if (!filter)
		return ret;
	ret = (int)filter->len;
	if (uinsns && seccomp_prog_to_user(filter->prog,
					   (uint64_t)(uintptr_t)uinsns) != 0)
		ret = -EFAULT;
	put_seccomp_filter(filter);
	return ret;
}

int64_t seccomp_get_metadata(process_t *t, uint64_t size, void *umeta)
{
	struct seccomp_metadata meta = { 0 };
	struct seccomp_filter *filter;
	int ret = 0;

	if (!may_get_filters())
		return -EACCES;
	if (size < sizeof(meta.filter_off))
		return -EINVAL;
	if (size > sizeof(meta))
		size = sizeof(meta);
	if (copy_from_user(&meta.filter_off, umeta, sizeof(meta.filter_off)) != 0)
		return -EFAULT;
	filter = get_nth_filter(t, meta.filter_off, &ret);
	if (!filter)
		return ret;
	if (filter->log)
		meta.flags |= SECCOMP_FILTER_FLAG_LOG;
	put_seccomp_filter(filter);
	return copy_to_user(umeta, &meta, size) != 0 ? -EFAULT : (int64_t)size;
}

/* A mode is for ever: strict to filter, or back, there is no way. */
static bool seccomp_may_assign_mode(const process_t *p, int mode)
{
	return p->seccomp.mode == SECCOMP_MODE_DISABLED ||
	       p->seccomp.mode == mode;
}

/* The next thread of the process of @self after @t that may make a call. */
static process_t *seccomp_next_thread(const process_t *self, process_t *t)
{
	for (t = t ? t->next : process_list; t; t = t->next)
	{
		if (t != self && t->tgid == self->tgid && !t->seccomp.released)
			return t;
	}
	return NULL;
}

/* @old is what @filter was put on, however many times, or nothing. */
static bool seccomp_is_ancestor(const struct seccomp_filter *old,
				const struct seccomp_filter *filter)
{
	while (filter && filter != old)
		filter = filter->prev;
	return !old || filter;
}

/*
 * A thread of current @self with a filter that @self has not, which it would
 * lose, or in strict mode (Linux seccomp_can_sync_threads()): its number, or
 * -ESRCH when it has none here. 0 without one. Registry lock held.
 */
static pid_t seccomp_diverged_thread(const process_t *self)
{
	process_t *t = NULL;

	while ((t = seccomp_next_thread(self, t)))
	{
		pid_t nr;

		if (t->seccomp.mode == SECCOMP_MODE_DISABLED ||
		    (t->seccomp.mode == SECCOMP_MODE_FILTER &&
		     seccomp_is_ancestor(t->seccomp.filter, self->seccomp.filter)))
			continue;
		nr = task_pid_vnr(t);
		return nr ? nr : -ESRCH;
	}
	return 0;
}

/*
 * The filters of current @self, and its no_new_privs, for all its threads
 * (Linux seccomp_sync_threads()). One of them may run through its old filters
 * now: those are in the chain of the new one, so they stay. Registry lock
 * held.
 */
static void seccomp_sync_threads(const process_t *self)
{
	process_t *t = NULL;

	while ((t = seccomp_next_thread(self, t)))
	{
		struct seccomp_filter *old = t->seccomp.filter;

		get_filter_user(self->seccomp.filter);
		if (self->no_new_privs)
			t->no_new_privs = 1;
		seccomp_assign(t, SECCOMP_MODE_FILTER, self->seccomp.filter,
			       self->seccomp.filter_count);
		put_filter_user(old);
	}
}

static int64_t seccomp_set_mode_strict(void)
{
	process_t *self = process_get_current();
	uint64_t flags = process_registry_lock();
	int64_t ret = -EINVAL;

	if (seccomp_may_assign_mode(self, SECCOMP_MODE_STRICT))
	{
		seccomp_assign(self, SECCOMP_MODE_STRICT, NULL, 0);
		ret = 0;
	}
	process_registry_unlock(flags);
	return ret;
}

static int get_sock_fprog(struct sock_fprog *fprog, const void *uargs)
{
	struct compat_sock_fprog cprog;

	if (!in_compat_syscall())
		return copy_from_user(fprog, uargs, sizeof(*fprog)) != 0 ?
			       -EFAULT : 0;
	if (copy_from_user(&cprog, uargs, sizeof(cprog)) != 0)
		return -EFAULT;
	fprog->len = cprog.len;
	fprog->filter = compat_ptr(cprog.filter);
	return 0;
}

/* The filter of the struct sock_fprog at @uargs, for current @self. */
static int seccomp_prepare_filter(const process_t *self, const void *uargs,
				  struct seccomp_filter **out)
{
	struct seccomp_filter *filter;
	struct sock_fprog fprog;
	int ret = get_sock_fprog(&fprog, uargs);

	if (ret != 0)
		return ret;
	if (fprog.len == 0 || fprog.len > BPF_MAXINSNS)
		return -EINVAL;
	/*
	 * Else a program without privileges could choose what the calls of a
	 * set-user-ID one that it executes return.
	 */
	if (!self->no_new_privs &&
	    !ns_capable(current_user_ns(), CAP_SYS_ADMIN))
		return -EACCES;
	filter = kcalloc(1, sizeof(*filter));
	if (!filter)
		return -ENOMEM;
	ret = seccomp_prog_create((uint64_t)(uintptr_t)fprog.filter, fprog.len,
				  &filter->prog);
	if (ret != 0)
	{
		kfree(filter);
		return ret;
	}
	refcount_set(&filter->refs, 1);
	refcount_set(&filter->users, 1);
	mutex_init(&filter->notify_lock);
	init_waitqueue_head(&filter->wqh);
	filter->len = fprog.len;
	*out = filter;
	return 0;
}

/*
 * @filter goes before those of current @self. 0, -errno, or the number of the
 * thread that cannot have it too. Registry lock held.
 */
static int seccomp_attach_filter(process_t *self, unsigned int flags,
				 struct seccomp_filter *filter)
{
	const struct seccomp_filter *f;
	size_t total = filter->len;
	bool duplicate = false;
	pid_t diverged;

	for (f = self->seccomp.filter; f; f = f->prev)
	{
		total += f->len + FILTER_PENALTY;
		/* A call has one listener: which would answer it? */
		duplicate |= filter->notify && f->notify;
	}
	if (duplicate)
		return -EBUSY;
	if (total > MAX_INSNS_PER_PATH)
		return -ENOMEM;
	if (flags & SECCOMP_FILTER_FLAG_TSYNC)
	{
		diverged = seccomp_diverged_thread(self);
		if (diverged)
			return flags & SECCOMP_FILTER_FLAG_TSYNC_ESRCH ?
				       -ESRCH : diverged;
	}
	filter->log = (flags & SECCOMP_FILTER_FLAG_LOG) != 0;
	filter->wait_killable_recv =
		(flags & SECCOMP_FILTER_FLAG_WAIT_KILLABLE_RECV) != 0;
	filter->restart_before_recv =
		(flags & SECCOMP_FILTER_FLAG_RESTART_BEFORE_RECV) != 0;
	/* The reference of the task to its last one is the new one's now. */
	filter->prev = self->seccomp.filter;
	seccomp_assign(self, SECCOMP_MODE_FILTER, filter,
		       self->seccomp.filter_count + 1);
	if (flags & SECCOMP_FILTER_FLAG_TSYNC)
		seccomp_sync_threads(self);
	return 0;
}

static int64_t seccomp_set_mode_filter(unsigned int flags, const void *uargs)
{
	process_t *self = process_get_current();
	struct seccomp_filter *filter;
	struct file *listener = NULL;
	uint64_t irq;
	int fd = -1;
	int ret;

	if (flags & ~SECCOMP_FILTER_FLAGS)
		return -EINVAL;
	/* The number of a thread could be taken for the descriptor. */
	if ((flags & SECCOMP_FILTER_FLAG_NEW_LISTENER) &&
	    (flags & SECCOMP_FILTER_FLAG_TSYNC) &&
	    !(flags & SECCOMP_FILTER_FLAG_TSYNC_ESRCH))
		return -EINVAL;
	if ((flags & SECCOMP_LISTENER_FLAGS) &&
	    !(flags & SECCOMP_FILTER_FLAG_NEW_LISTENER))
		return -EINVAL;
	ret = seccomp_prepare_filter(self, uargs, &filter);
	if (ret != 0)
		return ret;
	if (flags & SECCOMP_FILTER_FLAG_NEW_LISTENER)
	{
		fd = get_unused_fd_flags(0, O_CLOEXEC);
		listener = fd < 0 ? NULL : seccomp_init_listener(filter);
		if (!listener)
		{
			if (fd >= 0)
				put_unused_fd(fd);
			seccomp_filter_free(filter);
			return fd < 0 ? fd : -ENOMEM;
		}
	}
	irq = process_registry_lock();
	ret = seccomp_may_assign_mode(self, SECCOMP_MODE_FILTER) ?
		      seccomp_attach_filter(self, flags, filter) : -EINVAL;
	process_registry_unlock(irq);
	if (ret == 0 && listener)
	{
		fd_install(fd, listener);
		return fd;
	}
	if (ret != 0)
	{
		if (listener)
		{
			seccomp_drop_listener(listener);
			put_unused_fd(fd);
		}
		seccomp_filter_free(filter);
	}
	return ret;
}

static int64_t seccomp_get_action_avail(const void *uaction)
{
	uint32_t action;

	if (copy_from_user(&action, uaction, sizeof(action)) != 0)
		return -EFAULT;
	switch (action)
	{
	case SECCOMP_RET_KILL_PROCESS:
	case SECCOMP_RET_KILL_THREAD:
	case SECCOMP_RET_TRAP:
	case SECCOMP_RET_ERRNO:
	case SECCOMP_RET_USER_NOTIF:
	case SECCOMP_RET_TRACE:
	case SECCOMP_RET_LOG:
	case SECCOMP_RET_ALLOW:
		return 0;
	default:
		return -EOPNOTSUPP;
	}
}

int64_t sys_seccomp(unsigned int op, unsigned int flags, void *uargs)
{
	switch (op)
	{
	case SECCOMP_SET_MODE_STRICT:
		return flags || uargs ? -EINVAL : seccomp_set_mode_strict();
	case SECCOMP_SET_MODE_FILTER:
		return seccomp_set_mode_filter(flags, uargs);
	case SECCOMP_GET_ACTION_AVAIL:
		return flags ? -EINVAL : seccomp_get_action_avail(uargs);
	case SECCOMP_GET_NOTIF_SIZES:
		return flags ? -EINVAL : seccomp_get_notif_sizes(uargs);
	default:
		return -EINVAL;
	}
}

int64_t prctl_get_seccomp(void)
{
	return process_get_current()->seccomp.mode;
}

int64_t prctl_set_seccomp(unsigned long mode, void *filter)
{
	switch (mode)
	{
	case SECCOMP_MODE_STRICT:
		/* Its argument means nothing there. */
		return sys_seccomp(SECCOMP_SET_MODE_STRICT, 0, NULL);
	case SECCOMP_MODE_FILTER:
		return sys_seccomp(SECCOMP_SET_MODE_FILTER, 0, filter);
	default:
		return -EINVAL;
	}
}

static bool log_ratelimit(void)
{
	const uint64_t now = ktime_get_ns();
	unsigned long flags = ir0_spin_lock_irqsave(&log_lock);
	bool ok;

	if (now - log_period_start >= LOG_PERIOD_NS)
	{
		log_period_start = now;
		log_lines = 0;
	}
	ok = log_lines < LOG_BURST;
	log_lines += ok;
	ir0_spin_unlock_irqrestore(&log_lock, flags);
	return ok;
}

/* The line Linux gives without an audit daemon (audit_seccomp()). */
static void seccomp_log(const process_t *p, const struct seccomp_data *sd,
			int sig, uint32_t action)
{
	if (!log_ratelimit())
		return;
	klog_notice_fmt("AUDIT",
			"type=%d uid=%d gid=%d pid=%d comm=\"%s\" sig=%d arch=%x syscall=%d compat=%d ip=0x%llx code=0x%x",
			AUDIT_SECCOMP, (int)p->uid, (int)p->gid,
			(int)p->task.pid, p->comm, sig, sd->arch, sd->nr,
			in_compat_syscall(),
			(unsigned long long)sd->instruction_pointer, action);
}

static void seccomp_data_fill(struct seccomp_data *sd,
			      const arch_syscall_frame_t *sf)
{
	unsigned int i;

	sd->nr = (int)syscall_frame_nr(sf);
	sd->arch = syscall_get_arch(sf);
	sd->instruction_pointer = syscall_frame_ip(sf);
	for (i = 0; i < 6; i++)
		sd->args[i] = syscall_frame_arg(sf, i);
}

/* Only current @p ends, by @sig (Linux do_exit(@sig)). */
static __attribute__((noreturn)) void seccomp_kill_thread(process_t *p, int sig)
{
	WRITE_ONCE(p->seccomp.mode, SECCOMP_MODE_DEAD);
	p->exit_signal = sig;
	process_exit(0);
}

static bool seccomp_last_thread(const process_t *p)
{
	uint64_t flags = process_registry_lock();
	const process_t *t;
	bool last = true;

	for (t = process_list; t && last; t = t->next)
		last = t == p || t->tgid != p->tgid || process_is_zombie(t);
	process_registry_unlock(flags);
	return last;
}

/* The handler of SIGSYS sees the call as it was made (SYS_SECCOMP). */
static void seccomp_trap(process_t *p, const struct seccomp_data *sd,
			 uint32_t data)
{
	siginfo_t info;

	syscall_frame_rollback(&p->syscall_frame);
	memset(&info, 0, sizeof(info));
	info.si_signo = SIGSYS;
	info.si_code = SYS_SECCOMP;
	info.si_errno = (int)data;
	info._sifields._sigsys.si_call_addr =
		(void *)(uintptr_t)sd->instruction_pointer;
	info._sifields._sigsys.si_syscall = sd->nr;
	info._sifields._sigsys.si_arch = sd->arch;
	force_sig_info(p, SIGSYS, &info);
}

static __attribute__((noreturn)) void
seccomp_kill(process_t *p, const struct seccomp_data *sd, uint32_t action)
{
	seccomp_log(p, sd, SIGSYS, action);
	if (action == SECCOMP_RET_KILL_THREAD && !seccomp_last_thread(p))
		seccomp_kill_thread(p, SIGSYS);
	WRITE_ONCE(p->seccomp.mode, SECCOMP_MODE_DEAD);
	syscall_frame_rollback(&p->syscall_frame);
	signal_exit_current(SIGSYS);
}

/*
 * The least permissive of what the filters say, all of which run: the lowest
 * as a signed number, and of equal ones the last installed (Linux
 * seccomp_run_filters()). *@match is whose it is, unless all allow the call.
 */
static uint32_t seccomp_run_filters(struct seccomp_filter *f,
				    const struct seccomp_data *sd,
				    struct seccomp_filter **match)
{
	uint32_t ret = SECCOMP_RET_ALLOW;

	/* There is one, or the mode would not say so. */
	if (!f)
		return SECCOMP_RET_KILL_PROCESS;
	for (; f; f = f->prev)
	{
		const uint32_t cur = seccomp_prog_run(f->prog, sd);

		if ((int32_t)(cur & SECCOMP_RET_ACTION_FULL) <
		    (int32_t)(ret & SECCOMP_RET_ACTION_FULL))
		{
			ret = cur;
			*match = f;
		}
	}
	return ret;
}

/*
 * The filters on the call in the frame of current @p. @traced: its tracer has
 * been asked, and may have made another call of it (Linux __seccomp_filter()).
 */
static int seccomp_filter_syscall(process_t *p, bool traced)
{
	struct seccomp_filter *match = NULL;
	struct seccomp_data sd;
	uint32_t action;
	uint32_t data;
	uint32_t ret;
	int skip;

	seccomp_data_fill(&sd, &p->syscall_frame);
	ret = seccomp_run_filters(smp_load_acquire(&p->seccomp.filter), &sd,
				  &match);
	action = ret & SECCOMP_RET_ACTION_FULL;
	data = ret & SECCOMP_RET_DATA;
	switch (action)
	{
	case SECCOMP_RET_ALLOW:
		return 0;
	case SECCOMP_RET_LOG:
		seccomp_log(p, &sd, 0, action);
		return 0;
	case SECCOMP_RET_ERRNO:
		if (data > SECCOMP_MAX_ERRNO)
			data = SECCOMP_MAX_ERRNO;
		syscall_frame_set_return(&p->syscall_frame,
					 (uint64_t)-(int64_t)data);
		break;
	case SECCOMP_RET_TRAP:
		seccomp_trap(p, &sd, data);
		break;
	case SECCOMP_RET_TRACE:
		if (traced)
			return 0;
		skip = ptrace_report_seccomp(p, data);
		if (skip == 0)
			return seccomp_filter_syscall(p, true);
		if (skip == -ENOSYS)
			syscall_frame_set_return(&p->syscall_frame,
						 (uint64_t)-(int64_t)ENOSYS);
		break;
	case SECCOMP_RET_USER_NOTIF:
		if (seccomp_user_notification(p, match, &sd) == 0)
			return 0;
		break;
	default:
		seccomp_kill(p, &sd, action);
	}
	if (match->log)
		seccomp_log(p, &sd, 0, action);
	return 1;
}

/* Strict mode has read, write, exit and the return from a signal handler. */
static void seccomp_strict_syscall(process_t *p)
{
	const uint64_t nr = syscall_frame_nr(&p->syscall_frame);
	struct seccomp_data sd;

	if (in_compat_syscall())
	{
		if (compat_seccomp_strict(nr))
			return;
	}
	else
	{
		switch (syscall_decode_number(nr))
		{
		case IR0_SYSCALL_READ:
		case IR0_SYSCALL_WRITE:
		case IR0_SYSCALL_EXIT:
		case IR0_SYSCALL_RT_SIGRETURN:
			return;
		default:
			break;
		}
	}
	seccomp_data_fill(&sd, &p->syscall_frame);
	seccomp_log(p, &sd, SIGKILL, SECCOMP_RET_KILL_THREAD);
	seccomp_kill_thread(p, SIGKILL);
}

int seccomp_syscall_enter(process_t *p)
{
	if (ptrace_suspends_seccomp(p))
		return 0;
	/* With that of seccomp_assign(): the bit was seen, so is the rest. */
	smp_rmb();
	switch (READ_ONCE(p->seccomp.mode))
	{
	case SECCOMP_MODE_FILTER:
		return seccomp_filter_syscall(p, false);
	case SECCOMP_MODE_STRICT:
		seccomp_strict_syscall(p);
		return 0;
	default:
		/* It should have ended at its last call. */
		seccomp_kill_thread(p, SIGKILL);
	}
}
