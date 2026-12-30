/* SPDX-License-Identifier: GPL-3.0-only */
/**
 * IR0 Kernel — Core system software
 * Copyright (C) 2026  Iván Rodriguez
 *
 * File: ptrace.c
 * Description: ptrace(2) (Linux kernel/ptrace.c): attaching, the stops a
 * tracee reports to its tracer's wait, and access to its memory and
 * registers while it is stopped.
 */

#include "process_internal.h"
#include <ir0/ptrace.h>
#include <ir0/regset.h>
#include <ir0/capability.h>
#include <ir0/compat.h>
#include <ir0/copy_user.h>
#include <ir0/errno.h>
#include <ir0/kmem.h>
#include <ir0/process.h>
#include <ir0/sched.h>
#include <ir0/signal_irq.h>
#include <ir0/signals.h>
#include <ir0/task_access.h>
#include <ir0/uio.h>
#include <ir0/user_namespace.h>
#include <linux/ptrace.h>
#include <linux/sched.h>
#include <linux/seccomp.h>
#include <string.h>

/* NT_PRSTATUS: the general registers regset. */

/* The state of @p while a tracer holds it, or NULL. */
static struct ptrace_state *ptrace_of(const process_t *p)
{
	return p->ptrace && p->ptrace->tracer ? p->ptrace : NULL;
}

int ptrace_traced_by(const process_t *child, pid_t tracer_tgid)
{
	return child->ptrace && child->ptrace->tracer &&
	       child->ptrace->tracer == tracer_tgid;
}

int ptrace_traced_by_other(const process_t *child, pid_t tgid)
{
	return child->ptrace && child->ptrace->tracer &&
	       child->ptrace->tracer != tgid;
}

pid_t ptrace_tracer(const process_t *p)
{
	const struct ptrace_state *ps = ptrace_of(p);

	return ps ? ps->tracer : 0;
}

int ptrace_in_stop(const process_t *p)
{
	const struct ptrace_state *ps = ptrace_of(p);

	return ps && ps->stopped;
}

int ptrace_stop_reportable(const process_t *child)
{
	const struct ptrace_state *ps = ptrace_of(child);

	return ps && ps->stopped && !ps->reported;
}

int ptrace_stop_status(const process_t *child)
{
	return (child->ptrace->exit_code << 8) | 0x7f;
}

void ptrace_stop_collected(process_t *child)
{
	child->ptrace->reported = 1;
}

/* The trace of @t is @ps, or none. Registry lock held. */
static void ptrace_set(process_t *t, struct ptrace_state *ps)
{
	t->ptrace = ps;
	WRITE_ONCE(t->syscall_work,
		   ps ? t->syscall_work | SYSCALL_WORK_PTRACE :
			t->syscall_work & ~SYSCALL_WORK_PTRACE);
}

/* Free the state of current @p once no tracer holds it. */
static void ptrace_release(process_t *p)
{
	struct ptrace_state *ps = NULL;
	uint64_t flags = process_registry_lock();

	if (p->ptrace && !p->ptrace->tracer)
	{
		ps = p->ptrace;
		ptrace_set(p, NULL);
	}
	process_registry_unlock(flags);
	if (ps)
		kfree(ps);
}

static int ptrace_fatal_pending(const process_t *p)
{
	return (signal_pending_set(p) & SIGNAL_MASK(SIGKILL)) != 0;
}

/*
 * ptrace_stop - Hold current @p in a stop that reports @code to the tracer
 * (Linux ptrace_stop()) until the tracer resumes or leaves it, or SIGKILL.
 * The tracer gets SIGCHLD and a wait asleep on @p wakes. Returns 0 when @p
 * did not stop: no tracer, or it is being killed.
 */
static int ptrace_stop(process_t *p, int code, enum ptrace_stop_kind kind)
{
	struct ptrace_state *ps = p->ptrace;
	process_t *tracer;
	uint64_t flags = process_registry_lock();

	if (!ps || !ps->tracer || ptrace_fatal_pending(p))
	{
		process_registry_unlock(flags);
		return 0;
	}
	/* A tracer that left before this new task was listed lets it go. */
	tracer = find_task_by_pid(ps->tracer);
	if (!tracer || process_group_dead(tracer))
	{
		ps->tracer = 0;
		process_registry_unlock(flags);
		return 0;
	}
	ps->exit_code = code;
	ps->stop_kind = kind;
	ps->reported = 0;
	ps->resume_sig = 0;
	ps->stopped = 1;
	(void)send_signal_locked(SIGCHLD, NULL, tracer, 1);
	process_wait_wake_blocked_parent(tracer, p);
	process_registry_unlock(flags);

	for (;;)
	{
		/* Blocked before the test: a resume in between wakes it. */
		set_current_state(PROCESS_BLOCKED);
		if (!ps->stopped || ptrace_fatal_pending(p))
			break;
		/*
		 * Linux JOBCTL_TRAP_NOTIFY: a listening tracee whose group stop
		 * ended leaves the stop to report it in a new one.
		 */
		if (ps->listening && !p->jobctl_stopped)
		{
			flags = process_registry_lock();
			ps->listening = 0;
			ps->trap_stop = 1;
			process_registry_unlock(flags);
			break;
		}
		schedule();
	}
	__set_current_state(PROCESS_RUNNING);
	flags = process_registry_lock();
	ps->stopped = 0;
	ps->listening = 0;
	process_registry_unlock(flags);
	return 1;
}

/*
 * The siginfo of a stop that is not a signal's (Linux ptrace_do_notify()):
 * @sig and the stop's code, from @p.
 */
static void ptrace_notify_info(struct ptrace_state *ps, const process_t *p,
			       int sig, int code)
{
	memset(&ps->siginfo, 0, sizeof(ps->siginfo));
	ps->siginfo.si_signo = sig;
	ps->siginfo.si_code = code;
	ps->siginfo._sifields._kill.si_pid = (int32_t)p->task.pid;
	ps->siginfo._sifields._kill.si_uid =
		from_kuid_munged(p->user_ns, p->uid);
	ps->has_siginfo = 1;
}

/*
 * A stop that is not a signal's: @p shows @code, and @sig as its signal
 * (Linux ptrace_notify()). Returns 0 when @p did not stop.
 */
static int ptrace_notify(process_t *p, int sig, int code,
			 enum ptrace_stop_kind kind)
{
	struct ptrace_state *ps = p->ptrace;
	int stopped;

	ptrace_notify_info(ps, p, sig, code);
	stopped = ptrace_stop(p, code, kind);
	ps->has_siginfo = 0;
	return stopped;
}

/*
 * A stop of a seized tracee's job control (Linux do_jobctl_trap()): the
 * group stop's signal, or SIGTRAP outside one, with PTRACE_EVENT_STOP.
 * Returns 0 when @p did not stop.
 */
static int ptrace_event_stop(process_t *p, int sig)
{
	return ptrace_notify(p, sig, sig | (PTRACE_EVENT_STOP << 8),
			     PTRACE_STOP_EVENT);
}

void ptrace_jobctl_trap(process_t *p)
{
	struct ptrace_state *ps;

	/* A trap left due by a change while listening asks for another. */
	while ((ps = ptrace_of(p)) && ps->trap_stop)
	{
		ps->trap_stop = 0;
		if (!ptrace_event_stop(p, SIGTRAP))
			break;
	}
	ptrace_release(p);
}

/*
 * A traced task in its group's stop stops for its tracer instead (Linux
 * do_signal_stop() -> do_jobctl_trap()): a seized one in a
 * PTRACE_EVENT_STOP, a legacy one in a stop that reports @sig. The tracer
 * resumes it, or keeps it with PTRACE_LISTEN until SIGCONT. Returns 0 when
 * @p is not traced.
 */
int ptrace_group_stop(process_t *p, int sig)
{
	struct ptrace_state *ps = ptrace_of(p);
	int stopped;

	if (!ps)
	{
		ptrace_release(p);
		return 0;
	}
	if (ps->seized)
		stopped = ptrace_event_stop(p, sig);
	else
	{
		ptrace_notify_info(ps, p, sig, SI_USER);
		stopped = ptrace_stop(p, sig, PTRACE_STOP_SIGNAL);
		ps->has_siginfo = 0;
	}
	ptrace_release(p);
	return stopped;
}

/*
 * PTRACE_O_TRACEEXIT (Linux ptrace_event(PTRACE_EVENT_EXIT) in do_exit()):
 * the tracer sees the task before it lets anything go, with the status
 * wait(2) will report in GETEVENTMSG.
 */
void ptrace_report_exit(process_t *p, int status)
{
	struct ptrace_state *ps = ptrace_of(p);

	if (!ps)
	{
		ptrace_release(p);
		return;
	}
	if (!(ps->options & PTRACE_O_TRACEEXIT))
		return;
	ps->message = (unsigned long)(unsigned int)status;
	(void)ptrace_notify(p, SIGTRAP, SIGTRAP | (PTRACE_EVENT_EXIT << 8),
			    PTRACE_STOP_EVENT);
	ptrace_release(p);
}

int ptrace_signal(process_t *p, int sig, siginfo_t *info)
{
	struct ptrace_state *ps = ptrace_of(p);
	int resume_sig;

	if (!ps)
	{
		ptrace_release(p);
		return sig;
	}
	ps->siginfo = *info;
	ps->has_siginfo = 1;
	if (!ptrace_stop(p, sig, PTRACE_STOP_SIGNAL))
	{
		ps->has_siginfo = 0;
		return sig;
	}
	ps->has_siginfo = 0;
	resume_sig = ps->resume_sig;
	if (resume_sig == sig)
		*info = ps->siginfo;
	else if (resume_sig)
	{
		/* Linux ptrace_signal(): another signal comes from the tracer. */
		memset(info, 0, sizeof(*info));
		info->si_signo = resume_sig;
		info->si_code = SI_USER;
		info->_sifields._kill.si_pid = (int32_t)ps->tracer;
	}
	ptrace_release(p);
	return resume_sig;
}

static int ptrace_syscall_stop_code(const struct ptrace_state *ps)
{
	return SIGTRAP | ((ps->options & PTRACE_O_TRACESYSGOOD) ? 0x80 : 0);
}

int ptrace_report_syscall_entry(process_t *p)
{
	struct ptrace_state *ps = ptrace_of(p);

	if (!ps)
	{
		ptrace_release(p);
		return 0;
	}
	if (ps->resume != PTRACE_RESUME_SYSCALL)
		return 0;
	ps->in_syscall = 1;
	ps->message = PTRACE_EVENTMSG_SYSCALL_ENTRY;
	syscall_frame_trace_entry(&p->syscall_frame);
	(void)ptrace_notify(p, SIGTRAP, ptrace_syscall_stop_code(ps),
			    PTRACE_STOP_SYSCALL_ENTRY);
	ptrace_release(p);
	return syscall_frame_nr(&p->syscall_frame) == (uint64_t)-1;
}

bool ptrace_suspends_seccomp(const process_t *p)
{
	const struct ptrace_state *ps = ptrace_of(p);

	return ps && (ps->options & PTRACE_O_SUSPEND_SECCOMP);
}

/*
 * 0, -EINVAL or -EPERM: may the caller trace with @options (Linux
 * check_ptrace_options())? Who suspends the filters of others is root, and has
 * none that it could get out of this way, suspended or not.
 */
static int ptrace_check_options(uint64_t options)
{
	const process_t *self = process_get_current();

	if (options & ~(uint64_t)PTRACE_O_MASK)
		return -EINVAL;
	if ((options & PTRACE_O_SUSPEND_SECCOMP) &&
	    (!capable(CAP_SYS_ADMIN) ||
	     self->seccomp.mode != SECCOMP_MODE_DISABLED ||
	     ptrace_suspends_seccomp(self)))
		return -EPERM;
	return 0;
}

int ptrace_report_seccomp(process_t *p, uint32_t data)
{
	struct ptrace_state *ps = ptrace_of(p);

	if (!ps || !(ps->options & PTRACE_O_TRACESECCOMP))
		return -ENOSYS;
	/* PTRACE_SYSCALL from here goes on to the exit stop of this call. */
	ps->in_syscall = 1;
	ps->message = data;
	syscall_frame_trace_entry(&p->syscall_frame);
	(void)ptrace_notify(p, SIGTRAP, SIGTRAP | (PTRACE_EVENT_SECCOMP << 8),
			    PTRACE_STOP_SECCOMP);
	ptrace_release(p);
	/* A task that dies did not wait for its tracer to see the call. */
	return ptrace_fatal_pending(p) ||
	       (int)syscall_frame_nr(&p->syscall_frame) < 0;
}

void ptrace_report_syscall_exit(process_t *p)
{
	struct ptrace_state *ps = ptrace_of(p);
	siginfo_t info;

	if (!ps)
	{
		ptrace_release(p);
		return;
	}
	if (ps->resume == PTRACE_RESUME_STEP)
	{
		/* Linux user_single_step_report(): the call was the step. */
		ps->in_syscall = 0;
		memset(&info, 0, sizeof(info));
		info.si_signo = SIGTRAP;
		info.si_code = TRAP_BRKPT;
		info._sifields._sigfault.si_addr =
			(void *)(uintptr_t)syscall_frame_ip(&p->syscall_frame);
		force_sig_info(p, SIGTRAP, &info);
		return;
	}
	if (!ps->in_syscall)
		return;
	ps->in_syscall = 0;
	if (ps->resume != PTRACE_RESUME_SYSCALL)
		return;
	ps->message = PTRACE_EVENTMSG_SYSCALL_EXIT;
	(void)ptrace_notify(p, SIGTRAP, ptrace_syscall_stop_code(ps),
			    PTRACE_STOP_SYSCALL_EXIT);
	ptrace_release(p);
}

int ptrace_handler_ends_step(process_t *p)
{
	struct ptrace_state *ps = ptrace_of(p);

	if (!ps || ps->resume != PTRACE_RESUME_STEP)
		return 0;
	ps->resume = PTRACE_RESUME_CONT;
	user_disable_single_step(p);
	return 1;
}

/* Linux signal_setup_done(): ptrace_notify(SIGTRAP). */
void ptrace_report_handler(process_t *p)
{
	struct ptrace_state *ps = ptrace_of(p);

	if (ps)
	{
		ptrace_notify_info(ps, p, SIGTRAP, SIGTRAP);
		(void)ptrace_stop(p, SIGTRAP, PTRACE_STOP_SIGNAL);
		ps->has_siginfo = 0;
	}
	ptrace_release(p);
}

/*
 * A successful execve enters the new image without the syscall return
 * path: its stops are here, the frame showing the new image entry with
 * the call's result 0 (Linux: the exec event, then the syscall exit).
 */
void ptrace_report_exec(process_t *p)
{
	struct ptrace_state *ps = ptrace_of(p);
	siginfo_t info;
	int sig;

	if (!ps)
	{
		ptrace_release(p);
		return;
	}
	/* The frame already holds the entry and stack of the image (exec_enter()). */
	syscall_frame_set_return(&p->syscall_frame, 0);
	if (ps->options & PTRACE_O_TRACEEXEC)
	{
		ps->message = (unsigned long)p->task.pid;
		(void)ptrace_notify(p, SIGTRAP, SIGTRAP | (PTRACE_EVENT_EXEC << 8),
			    PTRACE_STOP_EVENT);
	}
	ptrace_report_syscall_exit(p);
	ps = ptrace_of(p);
	if (!ps || ps->seized || (ps->options & PTRACE_O_TRACEEXEC))
		return;
	/* Linux: a legacy tracee stops with SIGTRAP after a successful exec. */
	memset(&info, 0, sizeof(info));
	info.si_signo = SIGTRAP;
	info.si_code = SI_USER;
	sig = ptrace_signal(p, SIGTRAP, &info);
	if (sig)
		(void)send_sig_info(sig, &info, p, 0);
}

/* Linux kernel_clone(): the event a clone with @flags reports. */
static int ptrace_clone_event(unsigned long flags)
{
	if (flags & CLONE_VFORK)
		return PTRACE_EVENT_VFORK;
	if ((flags & CSIGNAL) != SIGCHLD)
		return PTRACE_EVENT_CLONE;
	return PTRACE_EVENT_FORK;
}

int ptrace_init_task(process_t *child, process_t *parent,
		     unsigned long clone_flags)
{
	int event = ptrace_clone_event(clone_flags);
	struct ptrace_state *ps;
	struct ptrace_state *pps;
	uint64_t flags;

	if (!parent->ptrace || (clone_flags & CLONE_UNTRACED))
		return 0;
	ps = kmalloc(sizeof(*ps));
	if (!ps)
		return -ENOMEM;
	memset(ps, 0, sizeof(*ps));
	flags = process_registry_lock();
	pps = ptrace_of(parent);
	if (pps && ((clone_flags & CLONE_PTRACE) ||
		    (pps->options & (1UL << event))))
	{
		ps->tracer = pps->tracer;
		ps->tracer_capable = pps->tracer_capable;
		ps->seized = pps->seized;
		ps->options = pps->options;
		ps->resume = PTRACE_RESUME_CONT;
		ps->clone_event = (pps->options & (1UL << event)) ? event : 0;
		ps->new_task = 1;
		ptrace_set(child, ps);
		ps = NULL;
	}
	process_registry_unlock(flags);
	if (ps)
		kfree(ps);
	return 0;
}

void ptrace_report_new_task(process_t *p)
{
	struct ptrace_state *ps = ptrace_of(p);
	siginfo_t info;
	int stopped;
	int sig;

	if (!ps || !ps->new_task)
	{
		ptrace_release(p);
		return;
	}
	ps->new_task = 0;
	/* The registers the tracer sees: the clone call returning 0. */
	syscall_frame_set_return(&p->syscall_frame, 0);
	if (ps->seized)
		stopped = ptrace_event_stop(p, SIGTRAP);
	else
	{
		/* Linux: a legacy auto-attached child starts with SIGSTOP. */
		memset(&info, 0, sizeof(info));
		info.si_signo = SIGSTOP;
		info.si_code = SI_USER;
		sig = ptrace_signal(p, SIGSTOP, &info);
		if (sig)
			(void)send_sig_info(sig, &info, p, 0);
		stopped = 1;
	}
	/*
	 * The stop switched away in the kernel: the user registers, maybe
	 * changed by the tracer, are in the frame.
	 */
	if (stopped)
		process_apply_syscall_frame_to_task(
			&p->task, &p->syscall_frame,
			syscall_frame_return(&p->syscall_frame));
	ptrace_release(p);
}

void ptrace_report_clone(process_t *p, pid_t child)
{
	struct ptrace_state *ps = ptrace_of(p);
	process_t *c;
	uint64_t flags;
	int event = 0;

	if (!ps)
	{
		ptrace_release(p);
		return;
	}
	flags = process_registry_lock();
	c = find_task_by_vpid(child);
	if (c && c->ptrace && c->ptrace->tracer == ps->tracer)
	{
		event = c->ptrace->clone_event;
		c->ptrace->clone_event = 0;
	}
	process_registry_unlock(flags);
	if (!event)
		return;
	/* Linux wakes the child before this stop. */
	process_fork_wake_pending(p);
	ps->message = (unsigned long)child;
	(void)ptrace_notify(p, SIGTRAP, SIGTRAP | (event << 8),
			    PTRACE_STOP_EVENT);
	ptrace_release(p);
}

void ptrace_report_vfork_done(process_t *p, pid_t child)
{
	struct ptrace_state *ps = ptrace_of(p);

	if (!ps)
	{
		ptrace_release(p);
		return;
	}
	if (!(ps->options & PTRACE_O_TRACEVFORKDONE))
		return;
	ps->message = (unsigned long)child;
	(void)ptrace_notify(p, SIGTRAP, SIGTRAP | (PTRACE_EVENT_VFORK_DONE << 8),
			    PTRACE_STOP_EVENT);
	ptrace_release(p);
}

void ptrace_unlink(process_t *t, int sig)
{
	struct ptrace_state *ps = t->ptrace;

	if (ps->stopped)
		user_disable_single_step(t);
	ps->tracer = 0;
	ps->resume_sig = sig;
	ps->resume = PTRACE_RESUME_CONT;
	ps->stopped = 0;
	if (!process_is_zombie(t))
		wake_up_process(t);
}

process_t *exit_ptrace(process_t *dying, process_t *released)
{
	process_t *t = process_list;

	while (t)
	{
		if (!ptrace_traced_by(t, dying->tgid))
		{
			t = t->next;
			continue;
		}
		if (!process_is_zombie(t) &&
		    (t->ptrace->options & PTRACE_O_EXITKILL))
			(void)send_signal_locked(SIGKILL, NULL, t, 1);
		ptrace_unlink(t, 0);
		if (!process_is_zombie(t))
			continue;
		/* It waited for its tracer to collect it, and may leave the list. */
		released = process_exit_report(t, released);
		t = process_list;
	}
	return released;
}

void ptrace_free(process_t *p)
{
	kfree(p->ptrace);
	p->ptrace = NULL;
}

bool ptrace_may_access(const process_t *t, unsigned int mode)
{
	const process_t *self = process_get_current();
	bool real;
	uint32_t uid;
	uint32_t gid;
	uint64_t caps;

	/* Boot code before the first task may look at any task. */
	if (!self)
		return true;
	real = (mode & PTRACE_MODE_REALCREDS) != 0;
	uid = real ? self->uid : self->euid;
	gid = real ? self->gid : self->egid;
	caps = real ? self->cap_permitted : self->cap_effective;

	/* Linux __ptrace_may_access(): the same thread group is always allowed. */
	if (t->tgid == self->tgid)
		return true;
	if (!(uid == t->uid && uid == t->euid && uid == t->suid &&
	      gid == t->gid && gid == t->egid && gid == t->sgid &&
	      t->user_ns == self->user_ns && !(t->cap_permitted & ~caps)) &&
	    !ns_capable(t->user_ns, CAP_SYS_PTRACE))
		return false;
	/* Linux task_still_dumpable(): dumpable, or CAP_SYS_PTRACE. */
	return t->dumpable || ns_capable(t->user_ns, CAP_SYS_PTRACE);
}

bool ptracer_capable(const process_t *t)
{
	const struct ptrace_state *ps = t->ptrace;

	return !ps || !ps->tracer || ps->tracer_capable;
}

/* The parent of @self has CAP_SYS_PTRACE. Registry lock held. */
static bool ptrace_parent_capable(const process_t *self)
{
	const process_t *parent = find_task_by_pid(self->ppid);

	return parent && task_ns_capable(parent, self->user_ns, CAP_SYS_PTRACE);
}

/* Linux cap_ptrace_traceme(): @parent has what @self has, or CAP_SYS_PTRACE. */
static bool ptrace_traceme_allowed(const process_t *self, const process_t *parent)
{
	return (self->user_ns == parent->user_ns &&
		!(self->cap_permitted & ~parent->cap_permitted)) ||
	       task_ns_capable(parent, self->user_ns, CAP_SYS_PTRACE);
}

/*
 * Start tracing @t for @tracer. A state left by a former tracer is reused.
 * Registry lock held.
 */
static int ptrace_link(process_t *t, pid_t tracer, int seized,
		       unsigned long options, struct ptrace_state **spare)
{
	struct ptrace_state *ps = t->ptrace;

	if (ps && ps->tracer)
		return -EPERM;
	if (!ps)
	{
		ps = *spare;
		*spare = NULL;
		ptrace_set(t, ps);
	}
	memset(ps, 0, sizeof(*ps));
	ps->tracer = tracer;
	/*
	 * PTRACE_TRACEME: the caller is the child, and the capability that
	 * counts is the parent's. PTRACE_ATTACH: the caller is the tracer.
	 */
	ps->tracer_capable = process_get_current()->tgid == tracer ?
		ns_capable(t->user_ns, CAP_SYS_PTRACE) : ptrace_parent_capable(t);
	ps->seized = seized;
	ps->options = options;
	ps->resume = PTRACE_RESUME_CONT;
	return 0;
}

static int64_t ptrace_traceme(process_t *self)
{
	struct ptrace_state *spare = kmalloc(sizeof(*spare));
	const process_t *parent;
	uint64_t flags;
	int ret;

	if (!spare)
		return -ENOMEM;
	flags = process_registry_lock();
	parent = self->ppid > 0 ? find_task_by_pid(self->ppid) : NULL;
	ret = parent && ptrace_traceme_allowed(self, parent) ?
	      ptrace_link(self, self->ppid, 0, 0, &spare) : -EPERM;
	process_registry_unlock(flags);
	if (spare)
		kfree(spare);
	return ret;
}

static int64_t ptrace_attach(process_t *self, pid_t pid, int seize,
			     uint64_t addr, uint64_t data)
{
	struct ptrace_state *spare;
	process_t *t;
	uint64_t flags;
	int ret;

	if (seize && (addr != 0 || (data & ~(uint64_t)PTRACE_O_MASK)))
		return -EIO;
	ret = seize ? ptrace_check_options(data) : 0;
	if (ret != 0)
		return ret;
	spare = kmalloc(sizeof(*spare));
	if (!spare)
		return -ENOMEM;
	flags = process_registry_lock();
	t = find_task_by_vpid(pid);
	if (!t || process_is_zombie(t))
		ret = -ESRCH;
	else if (t->tgid == self->tgid || t->mode != USER_MODE ||
		 !ptrace_may_access(t, PTRACE_MODE_REALCREDS))
		ret = -EPERM;
	else
		ret = ptrace_link(t, self->tgid, seize,
				  seize ? (unsigned long)data : 0, &spare);
	/* Linux ptrace_attach(): the tracee stops with SIGSTOP. */
	if (ret == 0 && !seize)
		(void)send_signal_locked(SIGSTOP, NULL, t, 0);
	process_registry_unlock(flags);
	if (spare)
		kfree(spare);
	return ret;
}

/*
 * The tracee @pid of @self, with a reference. Unless @any_state it must be
 * in a ptrace stop (Linux ptrace_check_attach()).
 */
static process_t *ptrace_get_tracee(process_t *self, pid_t pid, int any_state,
				    int *err)
{
	process_t *t;
	uint64_t flags = process_registry_lock();

	t = find_task_by_vpid(pid);
	if (!t || !ptrace_traced_by(t, self->tgid) ||
	    (!any_state && (!t->ptrace->stopped || t->ptrace->listening)))
	{
		process_registry_unlock(flags);
		*err = -ESRCH;
		return NULL;
	}
	get_task_struct(t);
	process_registry_unlock(flags);
	/*
	 * It says that it stops before it leaves its CPU, which has some of its
	 * registers until then (Linux wait_task_inactive()).
	 */
	if (!any_state)
		(void)atomic_cond_read_acquire(&t->task.on_cpu, !VAL);
	return t;
}

static enum ptrace_resume ptrace_resume_of(long request)
{
	if (request == PTRACE_SYSCALL)
		return PTRACE_RESUME_SYSCALL;
	return request == PTRACE_SINGLESTEP ? PTRACE_RESUME_STEP :
					      PTRACE_RESUME_CONT;
}

static int64_t ptrace_resume(process_t *t, long request, uint64_t data)
{
	uint64_t flags;
	int ret = 0;

	if (data > _NSIG)
		return -EIO;
	flags = process_registry_lock();
	user_disable_single_step(t);
	if (request == PTRACE_SINGLESTEP)
		ret = user_enable_single_step(t);
	if (ret < 0)
	{
		process_registry_unlock(flags);
		return ret;
	}
	if (request == PTRACE_DETACH)
		ptrace_unlink(t, (int)data);
	else
	{
		t->ptrace->resume = ptrace_resume_of(request);
		t->ptrace->resume_sig = (int)data;
		t->ptrace->stopped = 0;
		wake_up_process(t);
	}
	process_registry_unlock(flags);
	return 0;
}

/*
 * The first @len bytes of the registers @type in @view of stopped @t to
 * @ubuf, or from it if @set. The bytes copied.
 */
static int64_t ptrace_regset_copy(process_t *t,
				  const struct user_regset_view *view,
				  uint64_t type, int set, void *ubuf,
				  size_t len)
{
	const struct user_regset *rs = type <= UINT32_MAX ?
		user_regset_find(view, (uint32_t)type) : NULL;
	uint8_t *image __free(kfree) = NULL;
	int n;

	if (!rs || len % rs->size != 0 || (set && !rs->set))
		return -EINVAL;
	image = kmalloc(USER_REGSET_MAX);
	if (!image)
		return -ENOMEM;
	n = rs->get(t, image);
	if (n < 0)
		return n;
	if (len > (size_t)n)
		len = (size_t)n;
	if (!set)
		return copy_to_user(ubuf, image, len) ? -EFAULT : (int64_t)len;
	if (copy_from_user(image, ubuf, len))
		return -EFAULT;
	n = rs->set(t, image);
	return n < 0 ? n : (int64_t)len;
}

int64_t ptrace_getset_regs(process_t *t, uint32_t type, int set, void *ubuf)
{
	int64_t ret = ptrace_regset_copy(t, user_regset_view(in_compat_syscall()),
					 type, set, ubuf, USER_REGSET_MAX);

	return ret < 0 ? ret : 0;
}

/* The struct iovec at @uiov, in the tracer's ABI. */
static int get_regset_iov(struct iovec *iov, const void *uiov)
{
	struct compat_iovec compat;

	if (!in_compat_syscall())
		return copy_from_user(iov, uiov, sizeof(*iov)) ? -EFAULT : 0;
	if (copy_from_user(&compat, uiov, sizeof(compat)))
		return -EFAULT;
	iov->iov_base = compat_ptr(compat.iov_base);
	iov->iov_len = compat.iov_len;
	return 0;
}

/* Linux: only the length changes. */
static int put_regset_len(void *uiov, size_t len)
{
	const size_t at = long_user_bytes();

	return copy_to_user((uint8_t *)uiov + at, &len, at) ? -EFAULT : 0;
}

/*
 * PTRACE_GETREGSET / SETREGSET through a struct iovec. The registers are
 * those of the code @t runs, whatever the tracer is: by the length it gets a
 * tracer knows which ones (Linux task_user_regset_view()).
 */
static int64_t ptrace_regset(process_t *t, int set, uint64_t type,
			     uint64_t uiov)
{
	const struct user_regset_view *view =
		user_regset_view(compat_user_mode(&t->syscall_frame));
	struct iovec iov;
	int64_t ret = get_regset_iov(&iov, (const void *)uiov);

	if (ret)
		return ret;
	ret = ptrace_regset_copy(t, view, type, set, iov.iov_base, iov.iov_len);
	return ret < 0 ? ret : put_regset_len((void *)uiov, (size_t)ret);
}

/* PTRACE_GET_SYSCALL_INFO for the stop @t is in. */
static int64_t ptrace_syscall_info(process_t *t, uint64_t size, uint64_t udst)
{
	const arch_syscall_frame_t *sf = &t->syscall_frame;
	struct ptrace_syscall_info info;
	size_t n = offsetof(struct ptrace_syscall_info, entry);
	unsigned i;

	memset(&info, 0, sizeof(info));
	info.arch = syscall_get_arch(sf);
	info.instruction_pointer = syscall_frame_ip(sf);
	info.stack_pointer = syscall_frame_sp(sf);
	switch (t->ptrace->stop_kind)
	{
	case PTRACE_STOP_SYSCALL_ENTRY:
		info.op = PTRACE_SYSCALL_INFO_ENTRY;
		info.entry.nr = syscall_frame_nr(sf);
		for (i = 0; i < 6; i++)
			info.entry.args[i] = syscall_frame_arg(sf, i);
		n = offsetof(struct ptrace_syscall_info, entry.args) +
		    sizeof(info.entry.args);
		break;
	case PTRACE_STOP_SECCOMP:
		info.op = PTRACE_SYSCALL_INFO_SECCOMP;
		info.seccomp.nr = syscall_frame_nr(sf);
		for (i = 0; i < 6; i++)
			info.seccomp.args[i] = syscall_frame_arg(sf, i);
		info.seccomp.ret_data = (uint32_t)t->ptrace->message;
		n = offsetof(struct ptrace_syscall_info, seccomp.ret_data) +
		    sizeof(info.seccomp.ret_data);
		break;
	case PTRACE_STOP_SYSCALL_EXIT:
		info.op = PTRACE_SYSCALL_INFO_EXIT;
		info.exit.rval = (int64_t)syscall_frame_return(sf);
		info.exit.is_error = info.exit.rval < 0 &&
				     info.exit.rval >= -4095;
		n = offsetof(struct ptrace_syscall_info, exit.is_error) +
		    sizeof(info.exit.is_error);
		break;
	default:
		info.op = PTRACE_SYSCALL_INFO_NONE;
		break;
	}
	if (size > n)
		size = n;
	if (copy_to_user((void *)udst, &info, size))
		return -EFAULT;
	return (int64_t)n;
}

static int64_t ptrace_peek(process_t *t, uint64_t addr, uint64_t data)
{
	const int size = (int)long_user_bytes();
	uint64_t word;

	if (access_process_vm(t, addr, &word, size, FOLL_FORCE) != size)
		return -EIO;
	return copy_to_user((void *)data, &word, size) ? -EFAULT : 0;
}

static int64_t ptrace_poke(process_t *t, uint64_t addr, uint64_t data)
{
	const int size = (int)long_user_bytes();

	return access_process_vm(t, addr, &data, size,
				 FOLL_WRITE | FOLL_FORCE) == size ? 0 : -EIO;
}

/*
 * PTRACE_INTERRUPT (Linux): a seized tracee stops in a PTRACE_EVENT_STOP
 * at its next chance. One stopped already takes it once resumed, unless it
 * is listening: then it reports now.
 */
static int64_t ptrace_interrupt(process_t *t)
{
	struct ptrace_state *ps = t->ptrace;
	uint64_t flags;

	if (!ps->seized)
		return -EIO;
	flags = process_registry_lock();
	ps->trap_stop = 1;
	if (ps->listening)
	{
		ps->listening = 0;
		ps->stopped = 0;
	}
	if (!ps->stopped)
		ptrace_signal_wake_up(t);
	process_registry_unlock(flags);
	return 0;
}

/*
 * PTRACE_LISTEN (Linux): a seized tracee in a PTRACE_EVENT_STOP stays
 * stopped, and a wait reports it again when its group stop ends.
 */
static int64_t ptrace_listen(process_t *t)
{
	struct ptrace_state *ps = t->ptrace;
	uint64_t flags;

	if (!ps->seized || ps->stop_kind != PTRACE_STOP_EVENT ||
	    (ps->exit_code >> 8) != PTRACE_EVENT_STOP)
		return -EIO;
	flags = process_registry_lock();
	ps->listening = 1;
	/* The group stop is over already: report that now. */
	if (!t->jobctl_stopped)
		wake_up_process(t);
	process_registry_unlock(flags);
	return 0;
}

static int64_t ptrace_request(process_t *t, long request, uint64_t addr,
			      uint64_t data)
{
	struct ptrace_state *ps = t->ptrace;
	int ret;

	switch (request)
	{
	case PTRACE_PEEKTEXT:
	case PTRACE_PEEKDATA:
		return ptrace_peek(t, addr, data);
	case PTRACE_POKETEXT:
	case PTRACE_POKEDATA:
		return ptrace_poke(t, addr, data);
	case PTRACE_CONT:
	case PTRACE_SINGLESTEP:
	case PTRACE_SYSCALL:
	case PTRACE_DETACH:
		return ptrace_resume(t, request, data);
	case PTRACE_LISTEN:
		return ptrace_listen(t);
	case PTRACE_SETOPTIONS:
		ret = ptrace_check_options(data);
		if (ret == 0)
			ps->options = (unsigned long)data;
		return ret;
	case PTRACE_GETEVENTMSG:
		return copy_to_user((void *)data, &ps->message,
				    long_user_bytes()) ? -EFAULT : 0;
	case PTRACE_GETSIGINFO:
		if (!ps->has_siginfo)
			return -EINVAL;
		return copy_siginfo_to_user((void *)data, &ps->siginfo);
	case PTRACE_GETREGSET:
	case PTRACE_SETREGSET:
		return ptrace_regset(t, request == PTRACE_SETREGSET, addr, data);
	case PTRACE_GET_SYSCALL_INFO:
		return ptrace_syscall_info(t, addr, data);
	case PTRACE_SECCOMP_GET_FILTER:
		return seccomp_get_filter(t, addr, (void *)data);
	case PTRACE_SECCOMP_GET_METADATA:
		return seccomp_get_metadata(t, addr, (void *)data);
	default:
		return ptrace_isa_request(t, request, addr, data);
	}
}

int64_t sys_ptrace(long request, pid_t pid, uint64_t addr, uint64_t data)
{
	process_t *self = process_get_current();
	process_t *t __free(put_task) = NULL;
	int err = 0;

	if (request == PTRACE_TRACEME)
		return ptrace_traceme(self);
	if (request == PTRACE_ATTACH || request == PTRACE_SEIZE)
		return ptrace_attach(self, pid, request == PTRACE_SEIZE, addr,
				     data);
	t = ptrace_get_tracee(self, pid,
			      request == PTRACE_KILL ||
				      request == PTRACE_INTERRUPT,
			      &err);
	if (!t)
		return err;
	if (request == PTRACE_INTERRUPT)
		return ptrace_interrupt(t);
	if (request == PTRACE_KILL)
		return send_sig_info(SIGKILL, NULL, t, 1) < 0 ? -ESRCH : 0;
	return ptrace_request(t, request, addr, data);
}
