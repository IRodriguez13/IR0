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

#include <ir0/ptrace.h>
#include <ir0/capability.h>
#include <ir0/compat.h>
#include <ir0/copy_user.h>
#include <ir0/elf_core.h>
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
#include <string.h>

/* The PTRACE_O_* implemented. */
#define PTRACE_O_SUPPORTED                                                  \
	(PTRACE_O_TRACESYSGOOD | PTRACE_O_TRACEFORK | PTRACE_O_TRACEVFORK | \
	 PTRACE_O_TRACECLONE | PTRACE_O_TRACEEXEC |                         \
	 PTRACE_O_TRACEVFORKDONE | PTRACE_O_TRACEEXIT | PTRACE_O_EXITKILL)

/* NT_PRSTATUS: the general registers regset. */
#define PTRACE_NT_PRSTATUS 1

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

/* Free the state of current @p once no tracer holds it. */
static void ptrace_release(process_t *p)
{
	struct ptrace_state *ps = NULL;
	uint64_t flags = process_registry_lock();

	if (p->ptrace && !p->ptrace->tracer)
	{
		ps = p->ptrace;
		p->ptrace = NULL;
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
	if (!tracer)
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
 * A stop of a seized tracee's job control (Linux do_jobctl_trap()): the
 * group stop's signal, or SIGTRAP outside one, with PTRACE_EVENT_STOP.
 * Returns 0 when @p did not stop.
 */
static int ptrace_event_stop(process_t *p, struct ptrace_state *ps, int sig)
{
	int code = sig | (PTRACE_EVENT_STOP << 8);
	int stopped;

	ptrace_notify_info(ps, p, sig, code);
	stopped = ptrace_stop(p, code, PTRACE_STOP_EVENT);
	ps->has_siginfo = 0;
	return stopped;
}

void ptrace_jobctl_trap(process_t *p)
{
	struct ptrace_state *ps;

	/* A trap left due by a change while listening asks for another. */
	while ((ps = ptrace_of(p)) && ps->trap_stop)
	{
		ps->trap_stop = 0;
		if (!ptrace_event_stop(p, ps, SIGTRAP))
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
		stopped = ptrace_event_stop(p, ps, sig);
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
	(void)ptrace_stop(p, SIGTRAP | (PTRACE_EVENT_EXIT << 8),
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
	syscall_frame_trace_entry(&p->syscall_frame);
	(void)ptrace_stop(p, ptrace_syscall_stop_code(ps),
			  PTRACE_STOP_SYSCALL_ENTRY);
	ptrace_release(p);
	return syscall_frame_nr(&p->syscall_frame) == (uint64_t)-1;
}

void ptrace_report_syscall_exit(process_t *p)
{
	struct ptrace_state *ps = ptrace_of(p);

	if (!ps)
	{
		ptrace_release(p);
		return;
	}
	if (!ps->in_syscall)
		return;
	ps->in_syscall = 0;
	if (ps->resume != PTRACE_RESUME_SYSCALL)
		return;
	(void)ptrace_stop(p, ptrace_syscall_stop_code(ps),
			  PTRACE_STOP_SYSCALL_EXIT);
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
		(void)ptrace_stop(p, SIGTRAP | (PTRACE_EVENT_EXEC << 8),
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
		child->ptrace = ps;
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
		stopped = ptrace_stop(p, SIGTRAP | (PTRACE_EVENT_STOP << 8),
				      PTRACE_STOP_EVENT);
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
	(void)ptrace_stop(p, SIGTRAP | (event << 8), PTRACE_STOP_EVENT);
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
	(void)ptrace_stop(p, SIGTRAP | (PTRACE_EVENT_VFORK_DONE << 8),
			  PTRACE_STOP_EVENT);
	ptrace_release(p);
}

/* Is @t the last live task of its thread group? Registry lock held. */
static int ptrace_last_of_group(const process_t *t)
{
	const process_t *scan;

	for (scan = process_list; scan; scan = scan->next)
	{
		if (scan != t && scan->tgid == t->tgid &&
		    !process_is_zombie(scan))
			return 0;
	}
	return 1;
}

/* Let @t go, stopped or not, and wake it. Registry lock held. */
static void ptrace_unlink(process_t *t, int sig)
{
	struct ptrace_state *ps = t->ptrace;

	ps->tracer = 0;
	ps->resume_sig = sig;
	ps->resume = PTRACE_RESUME_CONT;
	ps->stopped = 0;
	wake_up_process(t);
}

void exit_ptrace(process_t *p)
{
	struct ptrace_state *own;
	process_t *t;
	uint64_t flags = process_registry_lock();

	own = p->ptrace;
	p->ptrace = NULL;
	if (ptrace_last_of_group(p))
	{
		for (t = process_list; t; t = t->next)
		{
			if (!ptrace_traced_by(t, p->tgid))
				continue;
			if (t->ptrace->options & PTRACE_O_EXITKILL)
				(void)send_signal_locked(SIGKILL, NULL, t, 1);
			ptrace_unlink(t, 0);
		}
	}
	process_registry_unlock(flags);
	if (own)
		kfree(own);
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
		t->ptrace = ps;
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

	if (seize && (addr != 0 || (data & ~(uint64_t)PTRACE_O_SUPPORTED)))
		return -EIO;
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
	return t;
}

static int64_t ptrace_resume(process_t *t, long request, uint64_t data)
{
	uint64_t flags;

	if (data > _NSIG)
		return -EIO;
	flags = process_registry_lock();
	if (request == PTRACE_DETACH)
		ptrace_unlink(t, (int)data);
	else
	{
		t->ptrace->resume = request == PTRACE_SYSCALL ?
				    PTRACE_RESUME_SYSCALL :
				    PTRACE_RESUME_CONT;
		t->ptrace->resume_sig = (int)data;
		t->ptrace->stopped = 0;
		wake_up_process(t);
	}
	process_registry_unlock(flags);
	return 0;
}

/* The native elf_gregset_t of stopped @t into @out; its size in bytes. */
static size_t get_native_gregs(const process_t *t, void *out)
{
	struct sigcontext ctx;
	size_t n;

	signal_fill_sigcontext_from_syscall_frame(
		&ctx, &t->syscall_frame, syscall_frame_return(&t->syscall_frame));
	n = elf_core_gregs(&ctx, process_tls_get(t), out);
	elf_core_thread_gregs(&t->task, out);
	return n;
}

static int set_native_gregs(process_t *t, const void *in)
{
	struct sigcontext ctx;
	uint64_t tls = process_tls_get(t);
	int ret = elf_core_set_thread_gregs(&t->task, in);

	if (ret < 0)
		return ret;
	signal_fill_sigcontext_from_syscall_frame(
		&ctx, &t->syscall_frame, syscall_frame_return(&t->syscall_frame));
	elf_core_set_gregs(&ctx, &tls, in);
	if (!signal_sigcontext_validate_and_sanitize(&ctx))
		return -EIO;
	signal_fill_syscall_frame_from_sigcontext(&t->syscall_frame, &ctx);
	if (tls != process_tls_get(t))
		process_tls_set(t, tls);
	return 0;
}

/* The same in the ABI of @compat, native if 0 (Linux user_regset_view). */
static size_t ptrace_get_gregs(const process_t *t, void *out, int compat)
{
	uint8_t native[ELF_CORE_REGS_MAX];

	if (!compat)
		return get_native_gregs(t, out);
	(void)get_native_gregs(t, native);
	return compat_core_gregs(out, native);
}

static int ptrace_set_gregs(process_t *t, const void *in, int compat)
{
	uint8_t native[ELF_CORE_REGS_MAX];

	if (!compat)
		return set_native_gregs(t, in);
	(void)get_native_gregs(t, native);
	compat_core_set_gregs(native, in);
	return set_native_gregs(t, native);
}

/* PTRACE_GETREGS and SETREGS have the registers of the tracer's ABI. */
int64_t ptrace_getregs(process_t *t, void *ubuf)
{
	uint8_t regs[ELF_CORE_REGS_MAX];
	size_t n = ptrace_get_gregs(t, regs, in_compat_syscall());

	return copy_to_user(ubuf, regs, n) ? -EFAULT : 0;
}

int64_t ptrace_setregs(process_t *t, const void *ubuf)
{
	uint8_t regs[ELF_CORE_REGS_MAX];
	size_t n = ptrace_get_gregs(t, regs, in_compat_syscall());

	if (copy_from_user(regs, ubuf, n))
		return -EFAULT;
	return ptrace_set_gregs(t, regs, in_compat_syscall());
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
 * PTRACE_GETREGSET / SETREGSET of NT_PRSTATUS through a struct iovec. The
 * registers are those of the code @t runs, whatever the tracer is: by the
 * length it gets a tracer knows which ones (Linux task_user_regset_view()).
 */
static int64_t ptrace_regset(process_t *t, int set, uint64_t type,
			     uint64_t uiov)
{
	const int compat = compat_user_mode(&t->syscall_frame);
	uint8_t regs[ELF_CORE_REGS_MAX];
	struct iovec iov;
	size_t n;
	int ret;

	if (type != PTRACE_NT_PRSTATUS)
		return -EINVAL;
	ret = get_regset_iov(&iov, (const void *)uiov);
	if (ret)
		return ret;
	n = ptrace_get_gregs(t, regs, compat);
	if (iov.iov_len < n)
		n = iov.iov_len;
	if (set)
	{
		if (copy_from_user(regs, iov.iov_base, n))
			return -EFAULT;
		ret = ptrace_set_gregs(t, regs, compat);
	}
	else if (copy_to_user(iov.iov_base, regs, n))
		ret = -EFAULT;
	return ret ? ret : put_regset_len((void *)uiov, n);
}

/* PTRACE_PEEKUSER: a word of the general registers, 0 past them. */
static int64_t ptrace_peekuser(process_t *t, uint64_t addr, uint64_t data)
{
	uint8_t regs[ELF_CORE_REGS_MAX];
	size_t n = ptrace_get_gregs(t, regs, in_compat_syscall());
	const size_t size = long_user_bytes();
	uint64_t word = 0;

	if (addr & (size - 1))
		return -EIO;
	if (addr < n)
		memcpy(&word, regs + addr, size);
	return copy_to_user((void *)data, &word, size) ? -EFAULT : 0;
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

	switch (request)
	{
	case PTRACE_PEEKTEXT:
	case PTRACE_PEEKDATA:
		return ptrace_peek(t, addr, data);
	case PTRACE_POKETEXT:
	case PTRACE_POKEDATA:
		return ptrace_poke(t, addr, data);
	case PTRACE_PEEKUSR:
		return ptrace_peekuser(t, addr, data);
	case PTRACE_CONT:
	case PTRACE_SYSCALL:
	case PTRACE_DETACH:
		return ptrace_resume(t, request, data);
	case PTRACE_LISTEN:
		return ptrace_listen(t);
	case PTRACE_SETOPTIONS:
		if (data & ~(uint64_t)PTRACE_O_SUPPORTED)
			return -EINVAL;
		ps->options = (unsigned long)data;
		return 0;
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
