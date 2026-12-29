/**
 * IR0 Kernel — Core system software
 * Copyright (C) 2026  Iván Rodriguez
 *
 * This file is part of the IR0 Operating System.
 * Distributed under the terms of the GNU General Public License v3.0.
 * See the LICENSE file in the project root for full license information.
 *
 * File: syscalls.c
 * Description: Signal syscalls: rt_sigaction, rt_sigprocmask, rt_sigsuspend,
 *              kill, tkill, tgkill and rt_sigreturn (Linux kernel/signal.c
 *              syscall entry points).
 */

/* SPDX-License-Identifier: GPL-3.0-only */

#include <kernel/process/process_syscalls.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>
#include <ir0/abi/signal_contract.h>
#include <ir0/capability.h>
#include <ir0/context.h>
#include <ir0/clock.h>
#include <ir0/clock_wait.h>
#include <ir0/compat.h>
#include <ir0/copy_user.h>
#include <ir0/time_user.h>
#include <ir0/file.h>
#include <ir0/pid_namespace.h>
#include <ir0/pidfd.h>
#include <ir0/ptrace.h>
#include <ir0/sched.h>
#include <ir0/signal_irq.h>
#include <ir0/task_ops.h>
#include <ir0/timekeeping.h>
#include <ir0/tls.h>
#include <ir0/user_namespace.h>

static uint64_t rt_sigaction_mask_from_sigset(const sigset_t *set, size_t sigsetsize)
{
	uint64_t legacy64;

	if (sigsetsize == sizeof(uint64_t))
	{
		if (!set)
			return 0;
		memcpy(&legacy64, set, sizeof(legacy64));
		return legacy64;
	}
	return ir0_sigset_word(set);
}

static void rt_sigaction_mask_to_sigset(sigset_t *set, size_t sigsetsize, uint64_t mask)
{
	uint64_t legacy64;

	if (!set)
		return;

	if (sigsetsize == sizeof(uint64_t))
	{
		legacy64 = mask;
		memcpy(set, &legacy64, sizeof(legacy64));
		return;
	}
	ir0_sigset_set_word(set, mask);
}

/*
 * Callers pass sigsetsize=8 (_NSIG/8); user buffers are sized for the uapi layout,
 * not for IR0 internal struct sigaction.  Copy handler + flags + restorer +
 * mask64 (32 bytes), never sizeof(struct sigaction).
 */
static size_t rt_sigaction_user_copy_size(size_t sigsetsize)
{
	if (sigsetsize == sizeof(uint64_t))
		return offsetof(struct sigaction, sa_mask) + sizeof(uint64_t);
	return sizeof(struct sigaction);
}

static int sigaction_from_user(struct k_sigaction *ka,
			       const struct sigaction *act, size_t sigsetsize)
{
	struct sigaction kact;
	struct compat_sigaction cact;

	if (in_compat_syscall())
	{
		if (copy_from_user(&cact, act, sizeof(cact)) != 0)
			return -EFAULT;
		ka->handler = (void (*)(int))compat_ptr(cact.sa_handler);
		ka->restorer = (void (*)(void))compat_ptr(cact.sa_restorer);
		ka->flags = cact.sa_flags;
		ka->mask = cact.sa_mask[0] | (uint64_t)cact.sa_mask[1] << 32;
	}
	else
	{
		memset(&kact, 0, sizeof(kact));
		if (copy_from_user(&kact, act,
				   rt_sigaction_user_copy_size(sigsetsize)) != 0)
			return -EFAULT;
		ka->handler = kact.sa_handler;
		ka->restorer = kact.sa_restorer;
		ka->flags = (uint32_t)kact.sa_flags;
		ka->mask = rt_sigaction_mask_from_sigset(&kact.sa_mask,
							 sigsetsize);
	}
	ka->mask &= ~SIGNAL_UNBLOCKABLE;
	if (!(ka->flags & SA_RESTORER))
		ka->restorer = NULL;
	return 0;
}

static int sigaction_to_user(struct sigaction *oldact,
			     const struct k_sigaction *old, size_t sigsetsize)
{
	struct sigaction kold;
	struct compat_sigaction cold;

	if (in_compat_syscall())
	{
		cold.sa_handler = (compat_uptr_t)(uintptr_t)old->handler;
		cold.sa_restorer = (compat_uptr_t)(uintptr_t)old->restorer;
		cold.sa_flags = old->flags;
		cold.sa_mask[0] = (uint32_t)old->mask;
		cold.sa_mask[1] = (uint32_t)(old->mask >> 32);
		return copy_to_user(oldact, &cold, sizeof(cold)) != 0 ? -EFAULT
								      : 0;
	}
	memset(&kold, 0, sizeof(kold));
	kold.sa_handler = old->handler;
	kold.sa_restorer = old->restorer;
	kold.sa_flags = old->flags;
	rt_sigaction_mask_to_sigset(&kold.sa_mask, sigsetsize, old->mask);
	return copy_to_user(oldact, &kold,
			    rt_sigaction_user_copy_size(sigsetsize)) != 0 ?
		       -EFAULT : 0;
}

int64_t sys_rt_sigaction(int signum, const struct sigaction *act,
			 struct sigaction *oldact, size_t sigsetsize)
{
	struct k_sigaction ka;
	struct k_sigaction old;
	int ret;

	if (!process_get_current())
		return -ESRCH;
	if (!valid_signal(signum))
		return -EINVAL;
	if (signum == SIGKILL || signum == SIGSTOP)
		return -EINVAL;
	/* sigsetsize=8 (uapi compact) or sizeof(sigset_t); anything else -EINVAL. */
	if (sigsetsize != sizeof(uint64_t) &&
	    (sigsetsize != sizeof(sigset_t) || in_compat_syscall()))
		return -EINVAL;

	if (act)
	{
		ret = sigaction_from_user(&ka, act, sigsetsize);
		if (ret != 0)
			return ret;
	}
	ret = do_sigaction(signum, act ? &ka : NULL, &old);
	if (ret != 0 || !oldact)
		return ret;
	return sigaction_to_user(oldact, &old, sigsetsize);
}

int64_t sys_rt_sigprocmask(int how, const sigset_t *set, sigset_t *oldset,
			   size_t sigsetsize)
{
	sigset_t kset;
	uint64_t oldmask;
	uint64_t newmask;
	uint64_t legacy64;

	if (!process_get_current())
		return -ESRCH;
	if (sigsetsize != sizeof(sigset_t) && sigsetsize != sizeof(uint64_t))
		return -EINVAL;

	/*
	 * Linux sigprocmask(): read the new set, apply it, and only then
	 * report the old one, so a bad @how leaves *oldset untouched.
	 */
	oldmask = process_get_current()->signal_mask;
	if (set)
	{
		if (sigsetsize == sizeof(uint64_t))
		{
			if (copy_from_user(&legacy64, set, sizeof(legacy64)) != 0)
				return -EFAULT;
			newmask = legacy64;
		}
		else
		{
			if (copy_from_user(&kset, set, sizeof(kset)) != 0)
				return -EFAULT;
			newmask = ir0_sigset_word(&kset);
		}
		switch (how)
		{
		case SIG_BLOCK:
			set_current_blocked(oldmask | newmask);
			break;
		case SIG_UNBLOCK:
			set_current_blocked(oldmask & ~newmask);
			break;
		case SIG_SETMASK:
			set_current_blocked(newmask);
			break;
		default:
			return -EINVAL;
		}
	}

	if (oldset)
	{
		if (sigsetsize == sizeof(uint64_t))
		{
			legacy64 = oldmask;
			if (copy_to_user(oldset, &legacy64, sizeof(legacy64)) != 0)
				return -EFAULT;
		}
		else
		{
			ir0_sigset_set_word(&kset, oldmask);
			if (copy_to_user(oldset, &kset, sizeof(kset)) != 0)
				return -EFAULT;
		}
	}
	return 0;
}

/*
 * sys_rt_sigpending - Linux rt_sigpending(2) (do_sigpending()): the pending
 * signals the caller blocks. The kernel set is 8 bytes; a larger
 * @sigsetsize is EINVAL, a smaller one gets the low bytes.
 */
int64_t sys_rt_sigpending(sigset_t *set, size_t sigsetsize)
{
	uint64_t pending;

	if (!process_get_current())
		return -ESRCH;
	if (sigsetsize > sizeof(uint64_t))
		return -EINVAL;

	pending = signal_pending_set(process_get_current()) & process_get_current()->signal_mask;
	if (copy_to_user(set, &pending, sigsetsize) != 0)
		return -EFAULT;
	return 0;
}

/*
 * sys_rt_sigsuspend - Linux rt_sigsuspend(2): replace mask and wait for signal.
 * Always returns -EINTR when a non-blocked signal is pending (rt_sigsuspend(2)).
 */
int64_t sys_rt_sigsuspend(const sigset_t *mask, size_t sigsetsize)
{
	sigset_t kset;
	uint64_t saved_mask;
	size_t copy_bytes;

	if (!process_get_current())
		return -ESRCH;
	/*
	 * sigsetsize=8 (uapi compact) or sizeof(sigset_t), same contract as
	 * rt_sigaction above. Linux rt_sigsuspend() takes _NSIG/8 = 8, the
	 * kernel sigset width on x86-64 and arm64; the libc sigset_t is 128
	 * bytes and is never what a libc passes.
	 */
	if (!mask ||
	    (sigsetsize != sizeof(sigset_t) && sigsetsize != sizeof(uint64_t)))
		return -EINVAL;

	memset(&kset, 0, sizeof(kset));
	copy_bytes = (sigsetsize == sizeof(uint64_t)) ? sizeof(uint64_t)
						      : sizeof(sigset_t);
	if (copy_from_user(&kset, mask, copy_bytes) != 0)
		return -EFAULT;

	saved_mask = process_get_current()->signal_mask;
	set_current_blocked(rt_sigaction_mask_from_sigset(&kset, sigsetsize));

	for (;;)
	{
		/*
		 * prepare_to_wait: mark BLOCKED before testing for a signal, so
		 * one sent in between sets READY instead of being lost.
		 */
		set_current_state(PROCESS_BLOCKED);
		if (signal_pending(process_get_current()))
			break;
		schedule();
	}
	__set_current_state(PROCESS_RUNNING);

	/*
	 * Linux sigsuspend + set_restore_sigmask(): the handler runs with the
	 * temporary mask still installed and its frame saves the caller's;
	 * the syscall exit puts that back when no handler runs.
	 */
	process_get_current()->saved_sigmask = saved_mask;
	process_get_current()->restore_sigmask = 1;
	return -ERESTARTNOHAND;
}

/*
 * sys_rt_sigtimedwait - Linux rt_sigtimedwait(2) (do_sigtimedwait()): take
 * a pending signal of @uthese without running its handler, waiting up to
 * @uts (NULL: forever). While waiting the awaited signals are unblocked
 * and the caller's mask parks in real_blocked, so one that would be
 * ignored or kill at send time is queued for this task instead.
 * Returns the signal, -EAGAIN at the timeout, -EINTR when another
 * unblocked signal arrives (never restarted, as on Linux).
 */
int64_t sys_rt_sigtimedwait(const sigset_t *uthese, siginfo_t *uinfo,
			    const struct timespec *uts, size_t sigsetsize)
{
	process_t *p = process_get_current();
	struct timespec kts;
	sigset_t kset;
	siginfo_t info;
	uint64_t these;
	uint64_t deadline = 0;
	int sig;
	int ret = -EAGAIN;

	if (!p)
		return -ESRCH;
	if (sigsetsize != sizeof(sigset_t) && sigsetsize != sizeof(uint64_t))
		return -EINVAL;
	memset(&kset, 0, sizeof(kset));
	if (copy_from_user(&kset, uthese, sigsetsize) != 0)
		return -EFAULT;
	these = rt_sigaction_mask_from_sigset(&kset, sigsetsize) &
		~(SIGNAL_MASK(SIGKILL) | SIGNAL_MASK(SIGSTOP));
	if (uts)
	{
		if (get_timespec64(&kts, uts) != 0)
			return -EFAULT;
		ret = ir0_clock_deadline_ns(&kts, 0, 0, &deadline);
		if (ret)
			return ret;
		ret = -EAGAIN;
	}

	memset(&info, 0, sizeof(info));
	sig = signal_dequeue_set(p, these, &info);
	if (!sig)
	{
		p->real_blocked = p->signal_mask;
		set_current_blocked(p->signal_mask & ~these);
		if (uts)
			ir0_clock_wait_arm(p, deadline);
		for (;;)
		{
			/* prepare_to_wait: BLOCKED before the tests (no lost wake). */
			set_current_state(PROCESS_BLOCKED);
			if (signal_pending_set(p) & these)
				break;
			if (signal_pending(p))
			{
				ret = -EINTR;
				break;
			}
			if (uts && ktime_get_ns() >= deadline)
				break;
			if (uts && !ir0_clock_wait_armed(p))
				ir0_clock_wait_arm(p, deadline);
			schedule();
		}
		__set_current_state(PROCESS_RUNNING);
		if (uts)
			ir0_clock_wait_disarm(p);
		set_current_blocked(p->real_blocked);
		p->real_blocked = 0;
		sig = signal_dequeue_set(p, these, &info);
	}
	if (!sig)
		return ret;
	if (uinfo && copy_siginfo_to_user(uinfo, &info) != 0)
		return -EFAULT;
	return sig;
}

/*
 * May the caller send @sig to @target (Linux check_kill_permission())? A
 * thread of its own process, a task of its real or effective user, SIGCONT
 * within the session, or any task with CAP_KILL.
 */
static bool kill_permitted(const process_t *target, int sig)
{
	const process_t *self = process_get_current();

	return self->tgid == target->tgid ||
	       self->euid == target->suid || self->euid == target->uid ||
	       self->uid == target->suid || self->uid == target->uid ||
	       (sig == SIGCONT && self->sid == target->sid) ||
	       ns_capable(target->user_ns, CAP_KILL);
}

/* The siginfo kill() and tkill() report: the sender's pid and real uid. */
static void sender_info(siginfo_t *info, int sig, int code)
{
	memset(info, 0, sizeof(*info));
	info->si_signo = sig;
	info->si_code = code;
	/*
	 * As the sender sees itself; send_signal_locked() hides it from a
	 * namespace that does not see the sender.
	 */
	info->_sifields._kill.si_pid =
		(int32_t)pid_vnr(process_get_current()->tgid);
	info->_sifields._kill.si_uid =
		from_kuid_munged(current_user_ns(), process_get_current()->uid);
}

/*
 * Linux do_send_specific(): @sig with @info for the one thread @tid, in
 * thread group @tgid when @tgid > 0. Signal 0 checks existence and
 * permission only.
 */
static int64_t send_specific(pid_t tgid, pid_t tid, int sig,
			     const siginfo_t *info)
{
	uint64_t flags = process_registry_lock();
	process_t *p = find_task_by_vpid(tid);
	int64_t ret = 0;

	if (!p || (tgid > 0 && p->tgid != pid_from_vnr_locked(tgid)))
		ret = -ESRCH;
	else if (!kill_permitted(p, sig))
		ret = -EPERM;
	else if (sig != 0)
		ret = send_signal_locked(sig, info, p, 0);
	process_registry_unlock(flags);
	return ret;
}

/* Linux kill_proc_info(): the same for the whole process @pid is in. */
static int64_t kill_proc_info(int sig, const siginfo_t *info, pid_t pid)
{
	uint64_t flags = process_registry_lock();
	process_t *p = find_task_by_vpid(pid);
	int64_t ret = 0;

	if (!p)
		ret = -ESRCH;
	else if (sig < 0 || sig > _NSIG)
		ret = -EINVAL;
	else if (!kill_permitted(p, sig))
		ret = -EPERM;
	else if (sig != 0)
		ret = send_signal_locked(sig, info, p, 1);
	process_registry_unlock(flags);
	return ret;
}

/*
 * sys_tkill — Linux tkill(2) (x86-64 NR 200). A libc may implement raise()
 * and abort() with it; -ENOSYS there turns abort() into a crash.
 */
int64_t sys_tkill(pid_t tid, int sig)
{
	siginfo_t info;

	if (!process_get_current())
		return -ESRCH;
	if (sig < 0 || sig > _NSIG || tid <= 0)
		return -EINVAL;
	sender_info(&info, sig, SI_TKILL);
	return send_specific(0, tid, sig, &info);
}

int64_t sys_tgkill(pid_t tgid, pid_t tid, int sig)
{
	siginfo_t info;

	if (!process_get_current())
		return -ESRCH;
	if (sig < 0 || sig > _NSIG || tid <= 0 || tgid <= 0)
		return -EINVAL;
	sender_info(&info, sig, SI_TKILL);
	return send_specific(tgid, tid, sig, &info);
}

/*
 * Linux copy_siginfo_from_user() plus the do_rt_sigqueueinfo() rule: only
 * a process signalling itself may claim a kernel or kill() si_code
 * (>= 0) or SI_TKILL.
 */
static int64_t sigqueue_info_from_user(siginfo_t *info, const siginfo_t *uinfo,
				       int sig, pid_t tgid)
{
	if (copy_siginfo_from_user(info, uinfo) != 0)
		return -EFAULT;
	if ((info->si_code >= 0 || info->si_code == SI_TKILL) &&
	    tgid != pid_vnr(process_get_current()->tgid))
		return -EPERM;
	info->si_signo = sig;
	return 0;
}

/* sys_rt_sigqueueinfo - Linux rt_sigqueueinfo(2): sigqueue(3) to a process. */
int64_t sys_rt_sigqueueinfo(pid_t pid, int sig, const siginfo_t *uinfo)
{
	siginfo_t info;
	int64_t ret;

	if (!process_get_current())
		return -ESRCH;
	ret = sigqueue_info_from_user(&info, uinfo, sig, pid);
	if (ret != 0)
		return ret;
	return pid > 0 ? kill_proc_info(sig, &info, pid) : -ESRCH;
}

/* sys_rt_tgsigqueueinfo - Linux rt_tgsigqueueinfo(2): to one thread. */
int64_t sys_rt_tgsigqueueinfo(pid_t tgid, pid_t tid, int sig,
			      const siginfo_t *uinfo)
{
	siginfo_t info;
	int64_t ret;

	if (!process_get_current())
		return -ESRCH;
	if (tid <= 0 || tgid <= 0)
		return -EINVAL;
	ret = sigqueue_info_from_user(&info, uinfo, sig, tgid);
	if (ret != 0)
		return ret;
	if (sig < 0 || sig > _NSIG)
		return -EINVAL;
	return send_specific(tgid, tid, sig, &info);
}

/*
 * Linux kill_something_info() for @pid -1 (every user process the caller
 * sees but its init and itself) and __kill_pgrp_info() for @pid 0 (every
 * member of the process group @pgid, initial numbering, seen or not).
 * Registry lock held.
 */
static int64_t kill_many_locked(int signal, const siginfo_t *info, pid_t pid,
				pid_t pgid)
{
	process_t *scan;
	process_t *self = NULL;
	int count = 0;
	int sent = 0;

	for (scan = process_list; scan; scan = scan->next)
	{
		pid_t vnr = task_pid_vnr(scan);

		/* One delivery per process: its threads share the pgid. */
		if (scan->mode != USER_MODE || scan->task.pid != scan->tgid)
			continue;
		if (pid == -1)
		{
			if (vnr <= 1 || scan->task.pid == 1 ||
			    scan->tgid == process_get_current()->tgid)
				continue;
		}
		else if (scan->pgid != pgid)
			continue;
		count++;
		if (!kill_permitted(scan, signal))
			continue;
		if (signal != 0)
			signal_delay_for_forks(scan, signal);
		/* The caller last: a fatal signal to itself does not return. */
		if (scan->tgid == process_get_current()->tgid)
		{
			self = scan;
			continue;
		}
		/* A zombie still counts and takes the signal as a no-op (Linux). */
		if (signal == 0 || send_signal_locked(signal, info, scan, 1) == 0)
			sent++;
	}

	/*
	 * kill(-1) succeeds once any process qualified, even if permission was
	 * refused for all of them; a process group needs one delivery.
	 */
	if (self && (signal == 0 ||
		     send_signal_locked(signal, info, self, 1) == 0))
		sent++;
	if (count == 0)
		return -ESRCH;
	if (sent == 0 && pid != -1)
		return -EPERM;
	return 0;
}

/*
 * sys_kill - Linux kill(2). pid > 0 names one process; 0 and < -1 name a
 * process group; -1 names every user process except init and the caller
 * (Linux kill_something_info()). Kernel tasks never receive signals.
 */
int64_t sys_kill(pid_t pid, int signal)
{
	siginfo_t info;
	pid_t pgid;
	uint64_t flags;
	int64_t ret;

	if (!process_get_current())
		return -ESRCH;
	if (signal < 0 || signal > _NSIG)
		return -EINVAL;
	sender_info(&info, signal, SI_USER);

	if (pid > 0)
		return kill_proc_info(signal, &info, pid);
	if (pid == INT32_MIN)
		return -ESRCH;
	flags = process_registry_lock();
	pgid = (pid == 0) ? process_get_current()->pgid
			  : pid_from_vnr_locked(-pid);
	if (pid < -1 && !pgid)
		ret = -ESRCH;
	else
		ret = kill_many_locked(signal, &info, pid == -1 ? -1 : 0, pgid);
	process_registry_unlock(flags);
	return ret;
}

/*
 * The siginfo of pidfd_send_signal(2) for @t: a kill(2) one without
 * @uinfo, else the caller's, which only a process signalling itself may
 * give a kernel or kill() si_code (Linux copy_siginfo_from_user_any()).
 */
static int64_t pidfd_siginfo(siginfo_t *info, const siginfo_t *uinfo, int sig,
			     const process_t *t)
{
	if (!uinfo)
	{
		sender_info(info, sig, SI_USER);
		return 0;
	}
	if (copy_siginfo_from_user(info, uinfo) != 0)
		return -EFAULT;
	if (info->si_signo != sig)
		return -EINVAL;
	if ((info->si_code >= 0 || info->si_code == SI_TKILL) &&
	    t->task.pid != process_get_current()->tgid)
		return -EPERM;
	return 0;
}

/*
 * sys_pidfd_send_signal - Linux pidfd_send_signal(2): @sig to what @pidfd
 * names, its thread or its process by default, or as @flags say: the
 * thread, its thread group, or the process group it leads. The task must
 * be of the caller's pid namespace or one below it.
 */
int64_t sys_pidfd_send_signal(int pidfd, int sig, siginfo_t *uinfo,
			      unsigned int flags)
{
	struct file *f __free(fput) = NULL;
	siginfo_t info;
	process_t *t;
	uint64_t irq;
	int64_t ret;
	int thread;

	if (!process_get_current())
		return -ESRCH;
	if ((flags & ~(PIDFD_SIGNAL_THREAD | PIDFD_SIGNAL_THREAD_GROUP |
		       PIDFD_SIGNAL_PROCESS_GROUP)) ||
	    (flags & (flags - 1)))
		return -EINVAL;
	f = fget(pidfd);
	if (!f)
		return -EBADF;
	t = pidfd_task(f, &thread);
	if (!t)
		return -EBADF;
	if (!task_pid_vnr(t))
		return -EINVAL;
	if (!flags)
		flags = thread ? PIDFD_SIGNAL_THREAD : PIDFD_SIGNAL_THREAD_GROUP;
	if (sig < 0 || sig > _NSIG)
		return -EINVAL;
	ret = pidfd_siginfo(&info, uinfo, sig, t);
	if (ret != 0)
		return ret;
	irq = process_registry_lock();
	if (t->lifecycle == PROCESS_LIFECYCLE_DEAD)
		ret = -ESRCH;
	else if (flags == PIDFD_SIGNAL_PROCESS_GROUP)
		ret = kill_many_locked(sig, &info, 0, t->task.pid);
	else if (!kill_permitted(t, sig))
		ret = -EPERM;
	else if (sig != 0)
		ret = send_signal_locked(sig, &info, t,
					 flags == PIDFD_SIGNAL_THREAD_GROUP);
	process_registry_unlock(irq);
	return ret;
}

/*
 * sys_sigaltstack - Install or read the task's alternate signal stack
 * (Linux do_sigaltstack()). Either pointer may be NULL. A size below
 * MINSIGSTKSZ is ENOMEM. Changing the stack while the task is running on
 * it is EPERM. SS_DISABLE clears it.
 */
int64_t sys_sigaltstack(const struct sigaltstack *ss,
			struct sigaltstack *old_ss)
{
	struct sigaltstack kss;
	struct sigaltstack kold;
	struct compat_sigaltstack compat;
	int ret;

	if (!process_get_current())
		return -ESRCH;
	if (ss && in_compat_syscall())
	{
		if (copy_from_user(&compat, ss, sizeof(compat)) != 0)
			return -EFAULT;
		sigaltstack_from_compat(&kss, &compat);
	}
	else if (ss && copy_from_user(&kss, ss, sizeof(kss)) != 0)
		return -EFAULT;
	ret = do_sigaltstack(ss ? &kss : NULL, &kold);
	if (ret != 0 || !old_ss)
		return ret;
	if (!in_compat_syscall())
		return copy_to_user(old_ss, &kold, sizeof(kold)) != 0 ? -EFAULT
								     : 0;
	compat.ss_sp = (compat_uptr_t)(uintptr_t)kold.ss_sp;
	compat.ss_flags = kold.ss_flags;
	compat.ss_size = (uint32_t)kold.ss_size;
	return copy_to_user(old_ss, &compat, sizeof(compat)) != 0 ? -EFAULT : 0;
}

/**
 * sys_sigreturn - Return from signal handler (rt_sigreturn)
 *
 * Restores CPU state saved at signal delivery. Never returns on success.
 *
 * Linux rt_sigreturn takes no argument: a restorer is just
 *   mov $__NR_rt_sigreturn, %eax; syscall
 * and the handler's return leaves the user stack pointer at our struct
 * sigframe. The frame is copied from there and from nowhere else; a frame
 * that cannot be copied in or does not validate ends in SIGSEGV.
 */
int64_t sys_sigreturn(void)
{
	struct sigframe user_frame;
	struct sigcontext restored;
	struct sigcontext *restore_ctx = &restored;
	uint64_t user_sp;
	uint64_t mask;

	if (!process_get_current())
		return -ESRCH;

	if (process_get_current()->mode != USER_MODE)
		return 0;

	user_sp = process_syscall_sp(process_get_current());
	if (copy_from_user(&user_frame, (const void *)(uintptr_t)user_sp,
			   sizeof(user_frame)) != 0)
	{
		force_sigsegv(0);
		return -EFAULT;
	}
	restored = user_frame.ctx;
	mask = user_frame.oldmask;
	/* Linux restore_sigcontext(): the handler may edit uc_sigmask too. */
	ucontext_import(user_frame.ucontext,
			     user_sp + offsetof(struct sigframe, ucontext),
			     &restored, &mask);
	if (!signal_sigcontext_validate_and_sanitize(restore_ctx))
	{
		force_sigsegv(0);
		return -EFAULT;
	}

	set_current_blocked(mask);
	/* What it interrupted is over, or is here with its own arguments. */
	process_get_current()->restart_block.fn = NULL;

	/*
	 * Every register comes back, rcx/r11 included, so return through the
	 * full user-state path rather than the syscall exit. The syscall frame
	 * follows the restored context.
	 */
	task_load_sigcontext(&process_get_current()->task, restore_ctx);
	signal_fill_syscall_frame_from_sigcontext(&process_get_current()->syscall_frame,
						  restore_ctx);
	/*
	 * Linux syscall_exit_work(): the tracer sees this call's exit too, the
	 * restored registers in its frame. It does not return by the dispatcher.
	 */
	if (process_get_current()->ptrace)
		ptrace_report_syscall_exit(process_get_current());
	/*
	 * Linux exit_to_user_mode() after rt_sigreturn: a signal the restored
	 * mask unblocks runs now, saving the restored context in its frame.
	 */
	do_signal(process_get_current(), restore_ctx);
	process_apply_syscall_frame_to_task(&process_get_current()->task,
					    &process_get_current()->syscall_frame,
					    syscall_frame_return(
						    &process_get_current()->syscall_frame));
	switch_to_user_task(&process_get_current()->task);
	return 0;
}

int64_t set_restart_block(const struct restart_block *restart)
{
	process_get_current()->restart_block = *restart;
	return -ERESTART_RESTARTBLOCK;
}

/*
 * restart_syscall(2): what a stop, or another signal without a handler,
 * interrupted goes on. do_signal() makes the program call it; who calls it
 * with nothing to go on gets EINTR (Linux do_no_restart_syscall()).
 */
int64_t sys_restart_syscall(void)
{
	process_t *p = process_get_current();
	struct restart_block restart;

	if (!p)
		return -ESRCH;
	restart = p->restart_block;
	p->restart_block.fn = NULL;
	return restart.fn ? restart.fn(&restart) : -EINTR;
}

/**
 * sys_pause - Wait until a signal arrives (POSIX pause(2)).
 */
int64_t sys_pause(void)
{
	if (!process_get_current())
		return -ESRCH;

	for (;;)
	{
		/*
		 * prepare_to_wait: BLOCKED before the pending-signal test, so a
		 * signal racing the sleep sets READY instead of being lost.
		 */
		set_current_state(PROCESS_BLOCKED);
		if (signal_pending(process_get_current()))
			break;
		schedule();
	}
	__set_current_state(PROCESS_RUNNING);
	return -ERESTARTNOHAND;
}
