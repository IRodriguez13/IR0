/**
 * IR0 Kernel — Core system software
 * Copyright (C) 2026  Iván Rodriguez
 *
 * This file is part of the IR0 Operating System.
 * Distributed under the terms of the GNU General Public License v3.0.
 * See the LICENSE file in the project root for full license information.
 *
 * File: signals.c
 * Description: Basic signal implementation
 */

/* SPDX-License-Identifier: GPL-3.0-only */

#include <ir0/signals.h>
#include <ir0/pid_namespace.h>
#include <ir0/mm_range.h>
#include <ir0/sched.h>
#include <ir0/clock.h>
#include <ir0/compat.h>
#include <ir0/paging.h>
#include <ir0/signal_irq.h>
#include <ir0/sigtramp.h>
#include <ir0/fault.h>
#include <ir0/oops.h>
#include <ir0/posix_timers.h>
#include <ir0/signalfd.h>
#include <ir0/process.h>
#include <ir0/ptrace.h>
#include <ir0/process_domains.h>
#include <ir0/clone.h>
#include <ir0/coredump.h>
#include <ir0/errno.h>
#include <ir0/kmem.h>
#include <ir0/spinlock.h>
#include <ir0/user_namespace.h>
#include <stddef.h>
#include <string.h>
#include "signal_diag.h"

/* Default action Stop (Linux SIG_KERNEL_STOP_MASK). */
#define SIGNAL_STOP_SET                                  \
	(SIGNAL_MASK(SIGSTOP) | SIGNAL_MASK(SIGTSTP) |   \
	 SIGNAL_MASK(SIGTTIN) | SIGNAL_MASK(SIGTTOU))

/* Linux SYNCHRONOUS_MASK: fault signals are taken before the others. */
#define SIGNAL_SYNCHRONOUS_SET                                       \
	(SIGNAL_MASK(SIGSEGV) | SIGNAL_MASK(SIGBUS) | SIGNAL_MASK(SIGILL) | \
	 SIGNAL_MASK(SIGTRAP) | SIGNAL_MASK(SIGFPE) | SIGNAL_MASK(SIGSYS))

/* Where signal_setup_frame() left the handler frame. */
struct signal_frame_setup
{
	uint64_t sp;        /* handler entry SP (bottom of the return slot) */
	uint64_t restorer;  /* handler return address */
	uint64_t info_addr; /* &frame->info */
	uint64_t uctx_addr; /* &frame->ucontext */
};

/* Why signal_setup_frame() could not build a frame (log tags). */
enum signal_frame_error
{
	SIGFRAME_OK = 0,
	SIGFRAME_BAD_SP,
	SIGFRAME_NO_RESTORER,
	SIGFRAME_COPY,
};

static int signal_setup_frame(process_t *p, int sig,
			      const struct k_sigaction *ka,
			      const struct sigcontext *ctx,
			      const siginfo_t *info,
			      struct signal_frame_setup *out);

/*
 * Guards every pending set and siginfo list (Linux sighand->siglock).
 * Senders run in IRQ context too (SIGALRM from the tick).
 */
static ir0_spinlock_t sigqueue_lock = IR0_SPINLOCK_INIT(IR0_LOCK_SUBSYS);

/*
 * Queued signals per user (Linux ucounts, UCOUNT_RLIMIT_SIGPENDING): each
 * queued siginfo is charged to the real uid of the task it is queued on
 * and counted against that task's RLIMIT_SIGPENDING. An account lives
 * while it has charges. Guarded by sigqueue_lock.
 */
struct sigpending_user
{
	struct sigpending_user *next;
	uint32_t uid;
	uint64_t count;
};

static struct sigpending_user *sigpending_users;

/*
 * A handler or restorer is a code address in the task's user window. It is
 * never copied through, and kernel-mode callers (ktest) must not widen it,
 * so this is the window arithmetic, not access_ok().
 */
static int signal_code_addr_ok(const void *addr)
{
	return mm_user_range_ok((uintptr_t)addr, sizeof(void *),
				mm_user_va_start(), mm_user_va_end());
}

/* What the caller's group does with @sig, the four fields of one sigaction(). */
static void current_sigaction(int sig, struct k_sigaction *ka)
{
	uint64_t flags = process_registry_lock();

	*ka = process_get_current()->sighand->action[sig];
	process_registry_unlock(flags);
}

/* The handler of @sig goes back to the default (SA_RESETHAND, a bad one). */
static void current_reset_handler(int sig)
{
	uint64_t flags = process_registry_lock();

	process_get_current()->sighand->action[sig].handler = SIG_DFL;
	process_registry_unlock(flags);
}

/*
 * The mask a handler frame saves (Linux sigmask_to_save()): the caller's own
 * mask while rt_sigsuspend runs with a temporary one.
 */
static uint64_t sigmask_to_save(const process_t *p)
{
	return p->restore_sigmask ? p->saved_sigmask : p->signal_mask;
}

static void signals_apply_handler_mask(process_t *p, int sig,
				       const struct k_sigaction *ka)
{
	uint64_t mask = p->signal_mask | ka->mask;

	if (!(ka->flags & SA_NODEFER))
		mask |= SIGNAL_MASK(sig);
	set_current_blocked(mask);
}

int signals_has_user_handler(process_t *p, int sig)
{
	void (*handler)(int);

	if (!p || !valid_signal(sig))
		return 0;
	if (p->signal_mask & SIGNAL_MASK(sig))
		return 0;
	handler = p->sighand->action[sig].handler;
	if (!handler || handler == SIG_DFL || handler == SIG_IGN)
		return 0;
	if (p->mode == USER_MODE &&
	    !signal_code_addr_ok((const void *)handler))
		return 0;
	return 1;
}

int signals_deliver_from_irq_frame(process_t *p, int sig, uint64_t *frame,
				   uint64_t fault_addr, int si_code)
{
	struct k_sigaction ka;
	struct sigcontext ctx;
	struct signal_frame_setup setup;
	siginfo_t info;

	if (!signals_has_user_handler(p, sig))
		return 0;
	if (!frame || p->mode != USER_MODE)
		return 0;

	current_sigaction(sig, &ka);

	memset(&ctx, 0, sizeof(ctx));
	signal_fill_sigcontext_from_irq_frame(&ctx, frame);
	/*
	 * Linux setup_rt_frame() then force_sigsegv() on failure: the frame
	 * is what lets the handler return (rt_sigreturn reads it back), so a
	 * fault whose frame cannot be built ends the task by SIGSEGV.
	 */
	memset(&info, 0, sizeof(info));
	info.si_signo = sig;
	info.si_code = si_code ? si_code : SI_KERNEL;
	if (si_code)
		info._sifields._sigfault.si_addr = (void *)(uintptr_t)fault_addr;
	if (ka.flags & SA_COMPAT_ABI)
	{
		signal_fill_syscall_frame_from_sigcontext(&p->syscall_frame, &ctx);
		if (compat_setup_frame(sig, &ka, &info, sigmask_to_save(p),
				       &ctx, &p->syscall_frame) != 0)
			signal_exit_current(SIGSEGV);
		compat_redirect_irq_frame(frame, &p->syscall_frame);
	}
	else
	{
		if (signal_setup_frame(p, sig, &ka, &ctx, &info, &setup) !=
		    SIGFRAME_OK)
		{
			signal_fill_syscall_frame_from_sigcontext(
				&p->syscall_frame, &ctx);
			signal_exit_current(SIGSEGV);
		}
		signal_redirect_irq_frame(frame, (void *)ka.handler, sig,
					  setup.sp, setup.info_addr,
					  setup.uctx_addr,
					  (ka.flags & SA_SIGINFO) ? 1 : 0,
					  setup.restorer);
	}
	process_save_user_exception_frame(frame);

	if (ka.flags & SA_RESETHAND)
		current_reset_handler(sig);

	signals_apply_handler_mask(p, sig, &ka);
	signal_flush(p, SIGNAL_MASK(sig));

	signal_trace(SIGNAL_TRACE_DELIVER_FAULT, p, sig, fault_addr,
		     sigcontext_ip(&ctx), (uint64_t)(uintptr_t)ka.handler);

	return 1;
}

static void signal_note_user_fault(process_t *p, const void *irq_frame)
{
	struct sigcontext ctx;

	memset(&ctx, 0, sizeof(ctx));
	signal_fill_sigcontext_from_irq_frame(&ctx, (const uint64_t *)irq_frame);
	signal_fill_syscall_frame_from_sigcontext(&p->syscall_frame, &ctx);
}

/* si_code of the signal @fault raises, 0 when it has no address. */
static int fault_si_code(const struct ir0_fault *fault)
{
	if (!fault)
		return 0;
	if (fault->si_code != 0)
		return fault->si_code;
	if (fault->kind == IR0_FAULT_PAGE)
		return fault->present ? SEGV_ACCERR : SEGV_MAPERR;
	return fault->addr != 0 ? SEGV_MAPERR : 0;
}

void force_sig_info(process_t *p, int sig, const siginfo_t *info)
{
	struct k_sigaction *ka = &p->sighand->action[sig];
	uint64_t flags = process_registry_lock();

	if ((p->signal_mask & SIGNAL_MASK(sig)) || ka->handler == SIG_IGN)
	{
		ka->handler = SIG_DFL;
		p->signal_mask &= ~SIGNAL_MASK(sig);
	}
	(void)send_signal_locked(sig, info, p, 0);
	process_registry_unlock(flags);
}

/*
 * The signal of a fault of traced @p waits for the way out of the exception:
 * there do_signal() stops @p for its tracer, which can change the registers,
 * drop the signal or give another one.
 */
static void signal_queue_fault(process_t *p, int sig,
			       const struct ir0_fault *fault)
{
	const int si_code = fault_si_code(fault);
	siginfo_t info;

	memset(&info, 0, sizeof(info));
	info.si_signo = sig;
	info.si_code = si_code ? si_code : SI_KERNEL;
	if (si_code)
		info._sifields._sigfault.si_addr =
			(void *)(uintptr_t)fault->addr;
	force_sig_info(p, sig, &info);
}

int signal_deliver_fault(int sig, const struct ir0_fault *fault,
			 void *irq_frame)
{
	process_t *p = process_get_current();

	if (!p || p->mode != USER_MODE)
		panic("fault signal without a user task");

	/*
	 * With a frame the faulting context is redirected into the handler
	 * now; replaying the instruction first would fault again.
	 */
	if (irq_frame)
	{
		if (p->ptrace)
		{
			signal_queue_fault(p, sig, fault);
			return 1;
		}
		if (signals_deliver_from_irq_frame(p, sig, irq_frame,
						   fault ? fault->addr : 0,
						   fault_si_code(fault)))
			return 1;
		/*
		 * Only a fault nobody handles is logged (Linux
		 * show_unhandled_signals): runtimes such as the JVM take
		 * SIGSEGV on purpose, for null checks and safepoints.
		 */
		ir0_log_user_fault(fault, (unsigned int)p->task.pid, p->comm);
		/*
		 * The task dies by the default action: its saved user state
		 * becomes the faulting one (Linux pt_regs), which a core dump
		 * reports.
		 */
		signal_note_user_fault(p, irq_frame);
		return 0;
	}
	if (signals_has_user_handler(p, sig))
	{
		signal_raise(p, sig);
		return 1;
	}
	ir0_log_user_fault(fault, (unsigned int)p->task.pid, p->comm);
	return 0;
}

void force_sig_fault(int sig, const struct ir0_fault *fault, void *irq_frame)
{
	/* As mm_page_fault_handle(): user mode had them on, and this may sleep. */
	const unsigned long flags = irq_save();

	enable_interrupts();
	if (!signal_deliver_fault(sig, fault, irq_frame))
		signal_exit_current(sig);
	irq_restore(flags);
}

void flush_signal_handlers(process_t *p)
{
	struct k_sigaction *ka;
	int sig;

	for (sig = 1; sig <= _NSIG; sig++)
	{
		ka = &p->sighand->action[sig];
		if (ka->handler != SIG_IGN)
			ka->handler = SIG_DFL;
		ka->flags = 0;
		ka->restorer = NULL;
		ka->mask = 0;
	}
}

/*
 * execve(2): the handlers go back to their defaults (ignored signals stay
 * ignored). The mask and what is pending are the new image's.
 */
void signals_reset_on_exec(process_t *p)
{
	uint64_t flags;

	p->sas_ss_sp = 0;
	p->sas_ss_size = 0;
	p->sas_ss_flags = SS_DISABLE;
	p->restart_block.fn = NULL;
	flags = process_registry_lock();
	flush_signal_handlers(p);
	process_registry_unlock(flags);
}

/* Default action Ign (Linux sig_kernel_ignore()). */
static int signal_default_ignored(int sig)
{
	return sig == SIGCHLD || sig == SIGWINCH || sig == SIGCONT ||
	       sig == SIGURG;
}

/* Default action Stop (Linux sig_kernel_stop()). */
static int signal_default_stops(int sig)
{
	return (SIGNAL_MASK(sig) & SIGNAL_STOP_SET) != 0;
}

uint64_t signal_pending_set(const process_t *p)
{
	if (!p)
		return 0;
	return p->signal_pending | (p->signal ? p->signal->shared_pending : 0);
}

/*
 * Unlink the entries of @list whose signal is in @mask onto @freed.
 * Caller holds sigqueue_lock.
 */
static void sigqueue_collect(struct sigqueue **list, uint64_t mask,
			     struct sigqueue **freed)
{
	struct sigqueue **pp = list;

	while (*pp)
	{
		struct sigqueue *q = *pp;

		if (mask & SIGNAL_MASK(q->info.si_signo))
		{
			*pp = q->next;
			q->next = *freed;
			*freed = q;
		}
		else
			pp = &q->next;
	}
}

/* Caller holds sigqueue_lock. */
static struct sigpending_user *sigpending_user_find(uint32_t uid)
{
	struct sigpending_user *u;

	for (u = sigpending_users; u; u = u->next)
	{
		if (u->uid == uid)
			return u;
	}
	return NULL;
}

/* Caller holds sigqueue_lock. */
static void sigpending_user_unlink(struct sigpending_user *u)
{
	struct sigpending_user **pp = &sigpending_users;

	while (*pp != u)
		pp = &(*pp)->next;
	*pp = u->next;
}

/*
 * Linux sigqueue_alloc(): charge @q to @t's real uid unless that passes
 * @t's RLIMIT_SIGPENDING; @override ignores the limit. A user with no
 * account yet takes *@spare. Returns 0, -EAGAIN past the limit, or
 * -ENOMEM when an account is needed and *@spare is NULL. Caller holds
 * sigqueue_lock.
 */
static int sigqueue_charge(struct sigqueue *q, const process_t *t,
			   int override, struct sigpending_user **spare)
{
	struct sigpending_user *u = sigpending_user_find(t->uid);

	if (!u)
	{
		if (!*spare)
			return -ENOMEM;
		u = *spare;
		*spare = NULL;
		u->uid = t->uid;
		u->count = 0;
		u->next = sigpending_users;
		sigpending_users = u;
	}
	if (!override &&
	    u->count >= t->rlimits[IR0_RLIMIT_SIGPENDING].rlim_cur)
	{
		if (u->count == 0)
		{
			sigpending_user_unlink(u);
			*spare = u;
		}
		return -EAGAIN;
	}
	u->count++;
	q->user = u;
	return 0;
}

/* Uncharge and free the list @q; an account left without charges goes. */
static void sigqueue_free(struct sigqueue *q)
{
	struct sigpending_user *dead = NULL;
	struct sigqueue *it;
	unsigned long flags;

	if (!q)
		return;
	flags = ir0_spin_lock_irqsave(&sigqueue_lock);
	for (it = q; it; it = it->next)
	{
		struct sigpending_user *u = it->user;

		if (u && --u->count == 0)
		{
			sigpending_user_unlink(u);
			u->next = dead;
			dead = u;
		}
	}
	ir0_spin_unlock_irqrestore(&sigqueue_lock, flags);
	while (q)
	{
		struct sigqueue *next = q->next;

		kfree(q);
		q = next;
	}
	while (dead)
	{
		struct sigpending_user *next = dead->next;

		kfree(dead);
		dead = next;
	}
}

/* Drop @mask from @p's own set and, with @shared, the group's set. */
static void signal_flush_sets(process_t *p, uint64_t mask, int shared)
{
	struct signal_struct *sig = p->signal;
	struct sigqueue *freed = NULL;
	unsigned long flags;

	flags = ir0_spin_lock_irqsave(&sigqueue_lock);
	p->signal_pending &= ~mask;
	sigqueue_collect(&p->sigqueue, mask, &freed);
	if (sig && shared)
	{
		sig->shared_pending &= ~mask;
		sigqueue_collect(&sig->shared_queue, mask, &freed);
	}
	ir0_spin_unlock_irqrestore(&sigqueue_lock, flags);
	sigqueue_free(freed);
}

void signal_raise(process_t *t, int sig)
{
	unsigned long flags = ir0_spin_lock_irqsave(&sigqueue_lock);

	t->signal_pending |= SIGNAL_MASK(sig);
	ir0_spin_unlock_irqrestore(&sigqueue_lock, flags);
}

void signal_flush(process_t *p, uint64_t mask)
{
	if (p)
		signal_flush_sets(p, mask, 1);
}

int signals_task_init(process_t *p, const process_t *parent,
		      unsigned long clone_flags)
{
	unsigned long flags;

	p->signal_pending = 0;
	p->sigqueue = NULL;
	p->signal = NULL;
	if (parent && (clone_flags & CLONE_THREAD) && parent->signal)
	{
		flags = ir0_spin_lock_irqsave(&sigqueue_lock);
		parent->signal->refcount++;
		ir0_spin_unlock_irqrestore(&sigqueue_lock, flags);
		p->signal = parent->signal;
		return 0;
	}
	p->signal = kmalloc(sizeof(*p->signal));
	if (!p->signal)
		return -ENOMEM;
	memset(p->signal, 0, sizeof(*p->signal));
	p->signal->refcount = 1;
	itimer_signal_init(p->signal);
	return 0;
}

struct signal_struct *signals_task_release(process_t *p)
{
	struct signal_struct *sig;
	unsigned long flags;
	int last = 0;

	if (!p)
		return NULL;
	signal_flush_sets(p, ~0ULL, 0);
	sig = p->signal;
	p->signal = NULL;
	if (!sig)
		return NULL;
	flags = ir0_spin_lock_irqsave(&sigqueue_lock);
	last = --sig->refcount == 0;
	ir0_spin_unlock_irqrestore(&sigqueue_lock, flags);
	return last ? sig : NULL;
}

/*
 * The group's signal_struct, unreachable now. Its timers end with it, and
 * waiting for a callback that is running takes no lock: the callbacks send
 * signals, which take the registry lock (Linux cancels real_timer in
 * do_exit() without siglock).
 */
void signal_struct_free(struct signal_struct *sig)
{
	if (!sig)
		return;
	(void)del_timer_sync(&sig->real_timer);
	posix_timers_exit(sig);
	sigqueue_free(sig->shared_queue);
	kfree(sig);
}

/*
 * dequeue_signal - Take one instance of @sig off @p's pending set into
 * @info (Linux collect_signal()). The bit stays set while another
 * real-time instance is queued. A bit with no entry was raised by the
 * kernel without info: SI_KERNEL. Returns 0 when another thread of the group
 * took it first.
 */
static int dequeue_signal(process_t *p, int sig, siginfo_t *info)
{
	struct signal_struct *group = p->signal;
	struct sigqueue **list = &p->sigqueue;
	uint64_t *set = &p->signal_pending;
	struct sigqueue **pp;
	struct sigqueue *q = NULL;
	struct sigqueue *r;
	unsigned long flags;
	int more = 0;

	flags = ir0_spin_lock_irqsave(&sigqueue_lock);
	/* Linux dequeue_signal(): the thread's own set before the group's. */
	if (!(*set & SIGNAL_MASK(sig)) && group)
	{
		list = &group->shared_queue;
		set = &group->shared_pending;
	}
	if (!(*set & SIGNAL_MASK(sig)))
	{
		ir0_spin_unlock_irqrestore(&sigqueue_lock, flags);
		return 0;
	}
	for (pp = list; *pp; pp = &(*pp)->next)
	{
		if ((*pp)->info.si_signo == sig)
		{
			q = *pp;
			*pp = q->next;
			break;
		}
	}
	for (r = q ? *pp : NULL; r; r = r->next)
	{
		if (r->info.si_signo == sig)
		{
			more = 1;
			break;
		}
	}
	if (!more)
		*set &= ~SIGNAL_MASK(sig);
	ir0_spin_unlock_irqrestore(&sigqueue_lock, flags);

	if (sig == SIGALRM)
		itimer_real_signal_taken(p);
	if (q)
	{
		*info = q->info;
		q->next = NULL;
		sigqueue_free(q);
		/* A timer's signal reports its overruns; the timer may queue again. */
		posix_timer_signal_taken(p, info);
		return 1;
	}
	memset(info, 0, sizeof(*info));
	info->si_signo = sig;
	info->si_code = SI_KERNEL;
	return 1;
}

int signal_dequeue_set(process_t *p, uint64_t set, siginfo_t *info)
{
	uint64_t pending;
	int sig;

	if (!p || !info)
		return 0;
	pending = signal_pending_set(p) & set;
	/* Linux next_signal(): synchronous signals first, then lowest number. */
	if (pending & SIGNAL_SYNCHRONOUS_SET)
		pending &= SIGNAL_SYNCHRONOUS_SET;
	for (sig = 1; sig <= _NSIG; sig++)
	{
		if ((pending & SIGNAL_MASK(sig)) && dequeue_signal(p, sig, info))
			return sig;
	}
	return 0;
}

/*
 * signal_pending - @p has a signal that must end an interruptible sleep
 * (Linux signal_pending()): pending and not blocked, or SIGKILL. Ignored
 * signals do not count, nor do those whose default action is to ignore
 * them (SIGCHLD, SIGWINCH, SIGCONT, SIGURG) while they have no handler,
 * unless the task is traced.
 */
int fatal_signal_pending(process_t *p)
{
	return p && (signal_pending_set(p) & SIGNAL_MASK(SIGKILL)) != 0;
}

int signal_pending(process_t *p)
{
	uint64_t pending = signal_pending_set(p);
	uint64_t deliverable;
	int sig;

	if (!p)
		return 0;
	if (p->jobctl_stop_pending || (pending & SIGNAL_MASK(SIGKILL)) ||
	    (p->ptrace && p->ptrace->trap_stop))
		return 1;
	if (pending == 0)
		return 0;

	deliverable = pending & ~p->signal_mask;
	/* Linux sig_ignored(): a tracer sees even the signals ignored. */
	if (deliverable && p->ptrace && p->ptrace->tracer)
		return 1;
	for (sig = 1; sig <= _NSIG && deliverable; sig++)
	{
		void (*handler)(int) = p->sighand->action[sig].handler;
		int caught = handler && handler != SIG_DFL && handler != SIG_IGN;

		if (!(deliverable & SIGNAL_MASK(sig)))
			continue;
		if (handler == SIG_IGN ||
		    (!caught && signal_default_ignored(sig)))
			deliverable &= ~SIGNAL_MASK(sig);
	}
	return deliverable != 0;
}

/*
 * Linux get_signal() on SIGNAL_UNKILLABLE: an init drops the default
 * action of a signal it let in while it blocked it, but SIGKILL's and
 * SIGSTOP's (sig_kernel_only()).
 */
static int signal_unkillable(const process_t *p, int sig)
{
	return sig != SIGKILL && sig != SIGSTOP && pid_ns_init_protected(p, sig);
}

/*
 * Linux sig_ignored(): a signal nobody will see is dropped at send time,
 * unless @t blocks it (the handler may change before it is unblocked).
 */
static int sig_ignored(const process_t *t, int sig)
{
	void (*handler)(int) = t->sighand->action[sig].handler;

	if (sig == SIGKILL || sig == SIGSTOP)
		return 0;
	if ((t->signal_mask | t->real_blocked) & SIGNAL_MASK(sig))
		return 0;
	/* Linux: a tracer may want to know of an ignored signal too. */
	if (t->ptrace && t->ptrace->tracer)
		return 0;
	return handler == SIG_IGN ||
	       (handler == SIG_DFL && signal_default_ignored(sig));
}

/*
 * Make @t run its signal work: a task asleep in an interruptible wait
 * that does not block @sig wakes up (Linux signal_wake_up()). SIGKILL and
 * SIGCONT always wake, SIGCONT also a stopped task; any other running task
 * is kicked into the kernel.
 *
 * The wakeup decides by the state, never a look at it first: a task about
 * to sleep sets its state and then tests what the caller just changed,
 * and only try_to_wake_up()'s barrier, paired with set_current_state()'s,
 * keeps both sides from missing each other.
 */
static void signal_wake(process_t *t, int sig)
{
	if ((sig == SIGKILL || sig == SIGCONT ||
	     !(t->signal_mask & SIGNAL_MASK(sig))) && wake_up_process(t))
	{
		signal_trace(SIGNAL_TRACE_WAKE, t, sig, 0, 0, 0);
		return;
	}
	kick_process(t);
}

/* Linux ptrace_signal_wake_up(): @t, asleep or running, sees its trap. */
void ptrace_signal_wake_up(process_t *t)
{
	if (!wake_up_process(t))
		kick_process(t);
}

void signal_kill_thread(process_t *t)
{
	signal_raise(t, SIGKILL);
	signal_wake(t, SIGKILL);
}

/*
 * Linux sig_fatal() in complete_signal(): @sig, taken by @t, ends its group
 * now. A Core-action signal does not: @t dumps its own core first. Neither
 * does a signal a sigwait asks for (real_blocked), nor any but SIGKILL on a
 * stopped task, which keeps it pending until SIGCONT, nor any but SIGKILL
 * on a traced one, whose tracer sees the signal first.
 */
static int sig_fatal(const process_t *t, int sig)
{
	void (*handler)(int) = t->sighand->action[sig].handler;

	if (sig == SIGKILL)
		return 1;
	return handler == SIG_DFL && !signal_default_ignored(sig) &&
	       !signal_default_stops(sig) && !sig_kernel_coredump(sig) &&
	       !(t->real_blocked & SIGNAL_MASK(sig)) && !t->jobctl_stopped &&
	       !t->ptrace;
}

/*
 * Linux complete_signal(): the thread that takes a signal sent to @t's
 * group. @t itself when it does not block @sig, otherwise another live
 * thread of the group that does not, or NULL when all block it (it then
 * stays pending for the group).
 */
static process_t *signal_pick_thread(process_t *t, int sig)
{
	process_t *scan;

	if (!(t->signal_mask & SIGNAL_MASK(sig)))
		return t;
	for (scan = process_list; scan; scan = scan->next)
	{
		if (scan == t || scan->tgid != t->tgid || scan->signal != t->signal)
			continue;
		if (process_is_zombie(scan) || !scan->sighand)
			continue;
		if (!(scan->signal_mask & SIGNAL_MASK(sig)))
			return scan;
	}
	return NULL;
}

/* A thread of @t's group that has not ended, or NULL. */
static process_t *signal_live_thread(const process_t *t)
{
	process_t *scan;

	for (scan = process_list; scan; scan = scan->next)
	{
		if (scan->tgid == t->tgid && !process_is_zombie(scan))
			return scan;
	}
	return NULL;
}

int sigchld_autoreaps(const process_t *parent)
{
	const process_t *t = signal_live_thread(parent);
	const struct k_sigaction *ka;

	if (!t || !t->sighand)
		return 0;
	ka = &t->sighand->action[SIGCHLD];
	return ka->handler == SIG_IGN || (ka->flags & SA_NOCLDWAIT);
}

static void signal_group_continue(process_t *t);

/* Drop @mask from every thread of @t's group. Registry lock held. */
static void signal_flush_group(process_t *t, uint64_t mask)
{
	process_t *scan;

	for (scan = process_list; scan; scan = scan->next)
	{
		if (scan->tgid == t->tgid)
			signal_flush(scan, mask);
	}
}

/*
 * Linux send_signal_locked(): the siginfo corrected for its receiver @t. A
 * task names itself by its number in its own pid namespace (Linux
 * prepare_kill_siginfo(), task_tgid_vnr()), which stays as it is, also
 * for a receiver of an ancestor namespace; only a receiver whose namespace
 * does not see the caller gets si_pid 0. si_uid is of the caller's user
 * namespace and becomes of @t's. The kernel's own (si_code > 0, SI_TIMER, SI_SIGIO)
 * carry no sender. Registry lock held.
 */
static void signal_info_for(siginfo_t *info, const process_t *t)
{
	const process_t *cur = process_get_current();
	int code = info->si_code;

	if (!cur || code > 0 || code == SI_TIMER || code == SI_SIGIO)
		return;
	if (!pid_nr_ns_locked(cur->tgid, task_active_pid_ns(t)))
		info->_sifields._kill.si_pid = 0;
	if (cur->user_ns != t->user_ns)
		info->_sifields._kill.si_uid = from_kuid_munged(t->user_ns,
			make_kuid(cur->user_ns, info->_sifields._kill.si_uid));
}

/*
 * Linux __send_signal_locked() and complete_signal(). Registry lock held: it
 * keeps @t and its thread group in place, also for an interrupt handler
 * that runs while another CPU forks or reaps.
 */
int send_signal_locked(int sig, const siginfo_t *info, process_t *t, int group)
{
	siginfo_t kinfo;
	siginfo_t fixed;
	struct sigpending_user *spare = NULL;
	struct sigqueue *q;
	struct sigqueue **list;
	uint64_t *set;
	unsigned long flags;
	uint64_t bit;
	int override;
	int ret;

	if (!t || !valid_signal(sig))
		return -EINVAL;
	if (!info)
	{
		memset(&kinfo, 0, sizeof(kinfo));
		kinfo.si_signo = sig;
		kinfo.si_code = SI_KERNEL;
		info = &kinfo;
	}
	/*
	 * An ended leader keeps the process's pid while other threads run: one
	 * of them takes the signal. A dead group takes it as a no-op (Linux).
	 */
	if (group && process_is_zombie(t))
		t = signal_live_thread(t);
	if (!t || !t->sighand || !t->signal || process_is_zombie(t))
		return 0;
	bit = SIGNAL_MASK(sig);
	if (info != &kinfo)
	{
		fixed = *info;
		signal_info_for(&fixed, t);
		info = &fixed;
	}

	signal_trace(SIGNAL_TRACE_SEND, t, sig, 0, 0, 0);

	/*
	 * kill(2): "The only signals that can be sent to process ID 1, the init
	 * process, are those for which init has explicitly installed signal
	 * handlers." Linux sig_task_ignored() drops the rest at send time
	 * instead of leaving them pending, but not one init blocks: its
	 * handler may change before it is unblocked (sig_ignored()).
	 */
	if (!((t->signal_mask | t->real_blocked) & bit) &&
	    pid_ns_init_protected(t, sig))
	{
		void (*handler)(int) = t->sighand->action[sig].handler;

		if (!handler || handler == SIG_DFL || handler == SIG_IGN)
			return 0;
	}

	/* Linux prepare_signal(): a stop and SIGCONT cancel each other. */
	if (signal_default_stops(sig))
		signal_flush_group(t, SIGNAL_MASK(SIGCONT));
	if (sig == SIGCONT)
		signal_group_continue(t);
	if (sig_ignored(t, sig))
		return 0;

	/* Linux ignore_signals(): nobody ends a kernel thread by a signal. */
	if (t->mode == KERNEL_MODE && sig_fatal(t, sig))
		return 0;

	list = group ? &t->signal->shared_queue : &t->sigqueue;
	set = group ? &t->signal->shared_pending : &t->signal_pending;

	/* Linux legacy_queue(): a standard signal is pending at most once. */
	if (sig < SIGRTMIN && (*set & bit))
		return 0;

	/*
	 * Linux __send_signal_locked(): a standard signal from the kernel or
	 * kill() (si_code >= 0) is queued past RLIMIT_SIGPENDING, nothing else.
	 */
	override = sig < SIGRTMIN && info->si_code >= 0;
	q = kmalloc(sizeof(*q));
	flags = ir0_spin_lock_irqsave(&sigqueue_lock);
	ret = q ? sigqueue_charge(q, t, override, &spare) : -ENOMEM;
	if (q && ret == -ENOMEM)
	{
		/* The receiver's user has no account yet. */
		ir0_spin_unlock_irqrestore(&sigqueue_lock, flags);
		spare = kmalloc(sizeof(*spare));
		flags = ir0_spin_lock_irqsave(&sigqueue_lock);
		ret = sigqueue_charge(q, t, override, &spare);
	}
	if (ret == 0)
	{
		struct sigqueue **tail = list;

		q->next = NULL;
		q->info = *info;
		q->info.si_signo = sig;
		while (*tail)
			tail = &(*tail)->next;
		*tail = q;
		q = NULL;
	}
	else if (sig >= SIGRTMIN && info->si_code != SI_USER &&
		 info->si_code != SI_KERNEL)
	{
		/* Linux __send_signal(): sigqueue past the limit is EAGAIN. */
		ir0_spin_unlock_irqrestore(&sigqueue_lock, flags);
		kfree(q);
		if (spare)
			kfree(spare);
		return -EAGAIN;
	}
	/* Otherwise the signal still arrives, without its info. */
	*set |= bit;
	ir0_spin_unlock_irqrestore(&sigqueue_lock, flags);
	if (q)
		kfree(q);
	if (spare)
		kfree(spare);
	signalfd_notify(t);

	if (group || (t->signal_mask & bit))
		t = signal_pick_thread(t, sig);
	if (!t)
		return 0;
	if (sig_fatal(t, sig))
		signal_group_kill(t, sig);
	else
		signal_wake(t, sig);
	return 0;
}

int signal_group_dying(const process_t *t)
{
	return (t->signal && t->signal->group_exit) ||
	       (signal_pending_set(t) & SIGNAL_MASK(SIGKILL));
}

void signal_retarget_shared(process_t *p)
{
	process_t *t;
	uint64_t todo;

	if (!p->signal || p->signal->group_exit || !p->signal->shared_pending)
		return;
	todo = p->signal->shared_pending & ~p->signal_mask;
	for (t = process_list; t && todo; t = t->next)
	{
		if (t == p || t->tgid != p->tgid || process_is_zombie(t) ||
		    !(todo & ~t->signal_mask))
			continue;
		todo &= t->signal_mask;
		if (t->state == PROCESS_BLOCKED)
			wake_up_process(t);
		else
			kick_process(t);
	}
}

void signal_inherit_delayed(process_t *child, uint64_t delayed)
{
	int sig;

	for (sig = 1; sig <= _NSIG && delayed; sig++)
	{
		if ((delayed & SIGNAL_MASK(sig)) && !sig_ignored(child, sig))
			child->signal->shared_pending |= SIGNAL_MASK(sig);
		delayed &= ~SIGNAL_MASK(sig);
	}
}

void signal_delay_for_forks(const process_t *leader, int sig)
{
	process_t *t;

	for (t = process_list; t; t = t->next)
	{
		if (t->tgid == leader->tgid && t->fork_pid)
			t->fork_delayed |= SIGNAL_MASK(sig);
	}
}

int send_sig_info(int sig, const siginfo_t *info, process_t *t, int group)
{
	uint64_t flags = process_registry_lock();
	int ret = send_signal_locked(sig, info, t, group);

	process_registry_unlock(flags);
	return ret;
}

/**
 * send_signal - Send signal to process
 */
int send_signal(int pid, int signal)
{
	process_t *proc;
	uint64_t flags;
	int ret = -1;

	if (signal < 0 || signal > _NSIG)
		return -1;
	flags = process_registry_lock();
	proc = find_task_by_pid(pid);
	/* kill(pid, 0) only asks whether the task exists. */
	if (proc)
		ret = signal == 0 || send_signal_locked(signal, NULL, proc, 1) == 0 ? 0 : -1;
	process_registry_unlock(flags);
	return ret;
}

int send_signal_pgrp(int32_t pgid, int signal)
{
	process_t *p;
	uint64_t flags;
	int n = 0;

	if (pgid <= 0 || signal < 0 || signal > _NSIG)
		return 0;

	flags = process_registry_lock();
	for (p = process_list; p; p = p->next)
	{
		/* One delivery per process: its threads share the pgid. */
		if ((int32_t)p->pgid != pgid || p->task.pid != p->tgid)
			continue;
		if (signal != 0)
			signal_delay_for_forks(p, signal);
		if (signal == 0 || send_signal_locked(signal, NULL, p, 1) == 0)
			n++;
	}
	process_registry_unlock(flags);
	return n;
}

/* Programs sized for the classic MINSIGSTKSZ still fit. */
_Static_assert(sizeof(struct sigframe) + SIGFRAME_RETURN_SLOT + 16UL <=
		       MINSIGSTKSZ,
	       "a signal frame fits the smallest alternate stack");

unsigned long signal_min_stack(void)
{
	return sizeof(struct sigframe) + SIGFRAME_RETURN_SLOT + 16UL;
}

/*
 * Linux get_sigframe() (arch/x86/kernel/signal.c, arch/arm64/kernel/
 * signal.c). SA_ONSTACK with an enabled alternate stack, and the
 * interrupted SP not already inside it, places the frame at the top of
 * that stack (no red zone). Otherwise the frame goes just below the
 * interrupted stack pointer, past the ABI red zone. Below the frame sits
 * the return slot on ISAs whose handlers return with a stack pop; the
 * handler starts with SP there. A frame that cannot be written makes the
 * copy fail and the task gets SIGSEGV, as with force_sigsegv().
 *
 * Returns the handler's SP and the frame address, or 0 when the chosen
 * stack cannot hold a frame.
 */
static uint64_t signal_pick_handler_sp(const process_t *p,
				       const struct k_sigaction *ka,
				       uint64_t saved_sp,
				       uint64_t *frame_addr_out)
{
	uint64_t frame_addr;
	uint64_t sp;
	uint64_t user_sp;
	int alt;

	alt = 0;
	sp = saved_sp;
	if ((ka->flags & SA_ONSTACK) && p->sas_ss_size != 0 &&
	    !process_on_altstack(p, saved_sp))
	{
		sp = p->sas_ss_sp + p->sas_ss_size;
		alt = 1;
	}

	if (!alt)
	{
		if (sp < SIGFRAME_RED_ZONE + sizeof(struct sigframe) +
				SIGFRAME_RETURN_SLOT + 16UL)
			return 0;
		frame_addr = (sp - SIGFRAME_RED_ZONE -
			      sizeof(struct sigframe)) & ~0xFUL;
		user_sp = frame_addr - SIGFRAME_RETURN_SLOT;
	}
	else
	{
		if (sp < sizeof(struct sigframe) + SIGFRAME_RETURN_SLOT)
			return 0;
		frame_addr = (sp - sizeof(struct sigframe)) & ~0xFUL;
		user_sp = frame_addr - SIGFRAME_RETURN_SLOT;
		if (user_sp < p->sas_ss_sp || frame_addr < p->sas_ss_sp)
			return 0;
	}

	*frame_addr_out = frame_addr;
	return user_sp;
}

/*
 * Return address for the handler of @ka: SA_RESTORER when the caller supplied
 * one, otherwise the kernel trampoline (Linux arm64 vDSO sigtramp). 0 when
 * the ISA requires SA_RESTORER and none was given (Linux x86-64). Like
 * Linux, a supplied restorer is not checked: the handler runs, and a bad
 * one faults when the handler returns to it.
 */
static uint64_t signal_handler_restorer(const struct k_sigaction *ka)
{
	if (!ka->restorer)
		return sigtramp_addr();
	return (uint64_t)(uintptr_t)ka->restorer;
}

/*
 * signal_setup_frame - Write @sig's handler frame for the interrupted
 * context @ctx to the user stack (Linux setup_rt_frame()).
 *
 * The one frame writer for every delivery: asynchronous signals and
 * synchronous CPU faults. Below the frame sits the return slot holding
 * the restorer on ISAs that return through the stack; rt_sigreturn finds
 * the frame at the handler's SP after the handler returns. @info is what
 * an SA_SIGINFO handler receives.
 *
 * Returns SIGFRAME_OK and fills @out, or why no frame was written.
 */
static int signal_setup_frame(process_t *p, int sig,
			      const struct k_sigaction *ka,
			      const struct sigcontext *ctx,
			      const siginfo_t *info,
			      struct signal_frame_setup *out)
{
	struct sigframe frame;
	uint64_t frame_addr;
	uint64_t user_sp;
	uint64_t restorer;

	user_sp = signal_pick_handler_sp(p, ka, sigcontext_sp(ctx), &frame_addr);
	if (user_sp == 0)
	{
		signal_trace(SIGNAL_TRACE_BAD_FRAME, p, sig, sigcontext_sp(ctx),
			     sigcontext_ip(ctx), 0);
		return SIGFRAME_BAD_SP;
	}
	restorer = signal_handler_restorer(ka);
	if (restorer == 0)
		return SIGFRAME_NO_RESTORER;

	memset(&frame, 0, sizeof(frame));
	frame.handler = ka->handler;
	frame.signum = sig;
	frame.ctx = *ctx;
	frame.oldmask = sigmask_to_save(p);
	frame.info = *info;
	frame.info.si_signo = sig;
	ucontext_export(ctx,
			     frame_addr + offsetof(struct sigframe, ucontext),
			     frame.oldmask, frame.ucontext);

	if (copy_to_user_mm(process_pgd(p), frame_addr, &frame,
			    sizeof(frame)) != 0 ||
	    (SIGFRAME_RETURN_SLOT != 0 &&
	     copy_to_user_mm(process_pgd(p), user_sp, &restorer,
			     SIGFRAME_RETURN_SLOT) != 0))
	{
		signal_trace(SIGNAL_TRACE_BAD_FRAME, p, sig, sigcontext_sp(ctx),
			     sigcontext_ip(ctx), frame_addr);
		return SIGFRAME_COPY;
	}

	out->sp = user_sp;
	out->restorer = restorer;
	out->info_addr = frame_addr + offsetof(struct sigframe, info);
	out->uctx_addr = frame_addr + offsetof(struct sigframe, ucontext);
	return SIGFRAME_OK;
}

void force_sigsegv(int sig)
{
	process_t *p = process_get_current();

	if (sig == SIGSEGV || !signals_has_user_handler(p, SIGSEGV))
		signal_exit_current(SIGSEGV);
	signal_raise(p, SIGSEGV);
}

/* Pending signals whose default action is Terminate, in handling order. */
static const int signal_default_terminate[] = {
	SIGSEGV, SIGFPE, SIGILL, SIGBUS, SIGTERM, SIGINT, SIGHUP, SIGQUIT,
	SIGABRT, SIGPIPE,
};

void signal_group_stop_check(process_t *t)
{
	process_t *leader = find_task_by_pid(t->tgid);
	process_t *scan;

	if (!leader || !leader->jobctl_group_stop || process_group_dead(leader))
		return;
	for (scan = process_list; scan; scan = scan->next)
	{
		if (scan->tgid == t->tgid && !process_is_zombie(scan) &&
		    !scan->jobctl_stopped)
			return;
	}
	leader->jobctl_stop_sig = leader->jobctl_group_stop;
	leader->jobctl_group_stop = 0;
	do_notify_parent_cldstop(leader, CLD_STOPPED);
}

/*
 * Take the pending stop signal @sig and start the group's stop. Both under
 * the registry lock its senders hold: a SIGCONT finds the signal pending or
 * the threads marked, never neither.
 */
static void signal_group_stop(process_t *p, int sig)
{
	process_t *leader;
	process_t *t;
	siginfo_t info;
	uint64_t flags = process_registry_lock();

	leader = find_task_by_pid(p->tgid);
	if (leader && dequeue_signal(p, sig, &info))
	{
		leader->jobctl_group_stop = sig;
		leader->jobctl_continued = 0;
		for (t = process_list; t; t = t->next)
		{
			if (t->tgid != p->tgid || process_is_zombie(t) ||
			    t->jobctl_stopped)
				continue;
			t->jobctl_stop_pending = 1;
			if (t != p)
				signal_wake(t, SIGCONT);
		}
	}
	process_registry_unlock(flags);
}

/*
 * do_signal_stop - Hold @p, part of a stopping group, until SIGCONT or
 * SIGKILL (Linux do_signal_stop()). The last thread to stop tells the
 * parent: SIGCHLD unless its handler has SA_NOCLDSTOP, and a wait(WUNTRACED)
 * asleep on the process wakes.
 */
static void do_signal_stop(process_t *p)
{
	uint64_t flags = process_registry_lock();
	process_t *leader = find_task_by_pid(p->tgid);
	int sig = 0;

	if (leader)
		sig = leader->jobctl_group_stop ? leader->jobctl_group_stop :
						 leader->jobctl_stop_sig;
	if (p->jobctl_stop_pending)
	{
		p->jobctl_stop_pending = 0;
		p->jobctl_stopped = 1;
		signal_group_stop_check(p);
	}
	process_registry_unlock(flags);

	/*
	 * A traced task stops for its tracer instead, which resumes it even
	 * while the group stays stopped (Linux do_signal_stop()).
	 */
	if (p->ptrace && sig && ptrace_group_stop(p, sig))
	{
		p->jobctl_stopped = 0;
		return;
	}

	for (;;)
	{
		/* Blocked before the test: a SIGCONT in between wakes it. */
		set_current_state(PROCESS_BLOCKED);
		if (!p->jobctl_stopped ||
		    (signal_pending_set(p) & SIGNAL_MASK(SIGKILL)))
			break;
		schedule();
	}
	__set_current_state(PROCESS_RUNNING);
	p->jobctl_stopped = 0;
}

/*
 * SIGCONT for the group of @t (Linux prepare_signal()): stop signals still
 * pending are gone, and every thread goes on. Registry lock held.
 */
static void signal_group_continue(process_t *t)
{
	process_t *leader = find_task_by_pid(t->tgid);
	process_t *scan;
	int was_stopped = leader && leader->jobctl_group_stop;

	for (scan = process_list; scan; scan = scan->next)
	{
		if (scan->tgid != t->tgid)
			continue;
		signal_flush(scan, SIGNAL_STOP_SET);
		scan->jobctl_stop_pending = 0;
		if (!scan->jobctl_stopped)
			continue;
		was_stopped = 1;
		scan->jobctl_stopped = 0;
		signal_wake(scan, SIGCONT);
	}
	if (!leader || !was_stopped)
		return;
	leader->jobctl_group_stop = 0;
	leader->jobctl_stop_sig = 0;
	leader->jobctl_continued = 1;
	do_notify_parent_cldstop(leader, CLD_CONTINUED);
}

void exit_if_killed(void)
{
	process_t *p = process_get_current();

	if (signal_pending_set(p) & SIGNAL_MASK(SIGKILL))
		signal_exit_current(SIGKILL);
}

/*
 * Take @sig for the handler get_signal() chose in @ka. One step with the
 * action, so SA_RESETHAND lets a single thread run the handler.
 */
static int claim_signal(process_t *p, int sig, siginfo_t *info,
			struct k_sigaction *ka)
{
	struct k_sigaction *cur = &p->sighand->action[sig];
	uint64_t flags = process_registry_lock();
	int taken = cur->handler == ka->handler && dequeue_signal(p, sig, info);

	if (taken)
	{
		*ka = *cur;
		if (ka->flags & SA_RESETHAND)
			cur->handler = SIG_DFL;
	}
	process_registry_unlock(flags);
	return taken;
}

/*
 * A traced task shows each signal it is about to act on to its tracer
 * first (Linux ptrace_signal() in get_signal()): the signal is taken, and
 * the one the tracer answers with is queued again for get_signal(), marked
 * in @passed so it does not stop twice.
 */
static void ptrace_pass_signals(process_t *p, uint64_t *passed)
{
	while (p->ptrace)
	{
		uint64_t ready = signal_pending_set(p) & ~p->signal_mask &
				 ~*passed & ~SIGNAL_MASK(SIGKILL);
		siginfo_t info;
		uint64_t flags;
		int taken;
		int sig;

		if (!ready)
			return;
		for (sig = 1; !(ready & SIGNAL_MASK(sig)); sig++)
			;
		flags = process_registry_lock();
		taken = dequeue_signal(p, sig, &info);
		process_registry_unlock(flags);
		if (!taken)
			continue;
		sig = ptrace_signal(p, sig, &info);
		exit_if_killed();
		if (!sig)
			continue;
		*passed |= SIGNAL_MASK(sig);
		(void)send_sig_info(sig, &info, p, 0);
	}
}

/*
 * get_signal - Apply the default actions of @p's pending signals (Linux
 * get_signal()) and return the next one whose user handler must run, or 0.
 *
 * SIGKILL and every uncaught signal whose default action is Term or Core
 * end the task here (the fault signals first); SIGSTOP and an uncaught
 * SIGTSTP/SIGTTIN/SIGTTOU sleep until SIGCONT. Ignored signals, and
 * uncaught ones whose default is Ign, are dropped; blocked ones stay
 * pending until unblocked, so a blocked SIGTERM never kills the task.
 */
static int get_signal(process_t *p, siginfo_t *info, struct k_sigaction *ka)
{
	uint64_t passed = 0;
	size_t i;
	int sig;

	exit_if_killed();
	if (p->ptrace)
		ptrace_jobctl_trap(p);
	ptrace_pass_signals(p, &passed);

	if (signal_pending_set(p) & SIGNAL_MASK(SIGSTOP))
		signal_group_stop(p, SIGSTOP);
	if (p->jobctl_stop_pending)
	{
		do_signal_stop(p);
		/*
		 * Linux "goto relock": a tracee starts over, its tracer sees the
		 * trap and the signals that came meanwhile before anything is
		 * taken or dropped. do_signal() calls again while any is pending.
		 */
		if (p->ptrace)
			return 0;
	}

	for (i = 0; i < sizeof(signal_default_terminate) /
			    sizeof(signal_default_terminate[0]); i++)
	{
		sig = signal_default_terminate[i];
		if (!(signal_pending_set(p) & SIGNAL_MASK(sig)))
			continue;
		if ((p->signal_mask & SIGNAL_MASK(sig)) ||
		    p->sighand->action[sig].handler == SIG_IGN ||
		    signals_has_user_handler(p, sig))
			continue;
		if (signal_unkillable(p, sig))
		{
			signal_flush(p, SIGNAL_MASK(sig));
			continue;
		}
		if (sig == SIGSEGV)
			signal_trace(SIGNAL_TRACE_KILL_SEGV, p, sig, 0, 0, 0);
		signal_exit_current(sig);
	}

	/*
	 * SIGCONT already woke a stopped task when it was sent; uncaught it
	 * is default-ignored below.
	 */
	/* Lowest number first (signal(7) for real-time signals). */
	for (sig = 1; sig <= _NSIG; sig++)
	{
		uint64_t bit = SIGNAL_MASK(sig);
		void (*handler)(int);

		if (!(signal_pending_set(p) & bit))
			continue;
		current_sigaction(sig, ka);
		handler = ka->handler;
		if (p->signal_mask & bit)
			continue;
		if (handler == SIG_IGN ||
		    (handler == SIG_DFL && (signal_default_ignored(sig) ||
					    signal_unkillable(p, sig))))
		{
			signal_flush(p, bit);
			continue;
		}
		if (handler == SIG_DFL && signal_default_stops(sig))
		{
			signal_group_stop(p, sig);
			do_signal_stop(p);
			continue;
		}
		/* Every other default action terminates (signal(7) Term/Core). */
		if (handler == SIG_DFL)
			signal_exit_current(sig);
		if (!signal_code_addr_ok((const void *)handler))
		{
			/* A handler outside userspace falls back to the default. */
			current_reset_handler(sig);
			signal_flush(p, bit);
			continue;
		}
		/* Taken by another thread, or its action changed: look again. */
		return claim_signal(p, sig, info, ka) ? sig : 0;
	}
	return 0;
}

/*
 * syscall_restart_or_eintr - Settle an interrupted syscall's result in @regs
 * (Linux handle_signal() / arch_do_signal_or_restart()). @handler says a
 * handler runs next; @sa_restart is its SA_RESTART. -ERESTARTSYS restarts
 * unless a handler without SA_RESTART runs, -ERESTARTNOHAND only when no
 * handler runs, -ERESTARTNOINTR always; otherwise the call fails with EINTR.
 * -ERESTART_RESTARTBLOCK is as -ERESTARTNOHAND, by restart_syscall(2).
 */
static void syscall_restart_or_eintr(arch_syscall_frame_t *regs, int handler,
				     int sa_restart)
{
	int restart;

	/* No system call is there, whatever a sigreturn put as its result. */
	if ((int64_t)syscall_frame_nr(regs) == -1)
		return;
	switch ((int64_t)syscall_frame_return(regs))
	{
	case -ERESTARTSYS:
		restart = !handler || sa_restart;
		break;
	case -ERESTARTNOHAND:
		restart = !handler;
		break;
	case -ERESTARTNOINTR:
		restart = 1;
		break;
	case -ERESTART_RESTARTBLOCK:
		if (!handler)
		{
			syscall_frame_restart_block(regs);
			return;
		}
		restart = 0;
		break;
	default:
		return;
	}

	if (restart)
		syscall_frame_restart(regs);
	else
		syscall_frame_set_return(regs, (uint64_t)(int64_t)-EINTR);
}

/*
 * The frame of @sig's handler goes on the user stack and @regs into the
 * handler (Linux setup_rt_frame()). 0 or -EFAULT.
 */
static int setup_rt_frame(process_t *p, int sig, const struct k_sigaction *ka,
			  const siginfo_t *info, const struct sigcontext *ctx,
			  arch_syscall_frame_t *regs)
{
	struct signal_frame_setup setup;

	if (ka->flags & SA_COMPAT_ABI)
		return compat_setup_frame(sig, ka, info, sigmask_to_save(p),
					  ctx, regs);
	if (signal_setup_frame(p, sig, ka, ctx, info, &setup) != SIGFRAME_OK)
		return -EFAULT;
	syscall_frame_set_ip(regs, (uint64_t)(uintptr_t)ka->handler);
	syscall_frame_set_sp(regs, setup.sp);
	syscall_frame_set_arg(regs, 0, (uint64_t)(uint32_t)sig);
	syscall_frame_set_arg(regs, 1, setup.info_addr);
	syscall_frame_set_arg(regs, 2, setup.uctx_addr);
	signal_set_return(regs, setup.restorer);
	return 0;
}

/*
 * handle_signal - Make @p return to userspace into @sig's handler (Linux
 * handle_signal()). The interrupted state goes into the handler frame for
 * rt_sigreturn: @interrupted when the caller has the full user context
 * (rt_sigreturn), otherwise the syscall frame with the syscall's settled
 * result. The syscall frame then enters the handler. Returns 1 when the
 * handler runs, 0 when it does not (no frame could be built). Handlers
 * nest: a signal not blocked while a handler runs gets its own frame below
 * the running handler's.
 */
static int handle_signal(process_t *p, int sig, const struct k_sigaction *ka,
			 const siginfo_t *info,
			 const struct sigcontext *interrupted)
{
	arch_syscall_frame_t *regs = &p->syscall_frame;
	const int stepping = p->ptrace && ptrace_handler_ends_step(p);
	struct sigcontext ctx;

	/* The frame has what a tracer changed in a stop since. */
	if (interrupted && !p->ptrace)
		ctx = *interrupted;
	else
		signal_fill_sigcontext_from_syscall_frame(&ctx, regs,
							  syscall_frame_return(regs));

	if (setup_rt_frame(p, sig, ka, info, &ctx, regs) != 0)
	{
		/* Linux force_sigsegv(): no frame, no handler. */
		force_sigsegv(sig);
		return 0;
	}

	signals_apply_handler_mask(p, sig, ka);
	p->restore_sigmask = 0;
	if (stepping)
		ptrace_report_handler(p);
	return 1;
}

void set_current_blocked(uint64_t mask)
{
	/*
	 * A sender marks the signal and then reads the mask, under the same
	 * lock: either it sees the new mask and wakes or kicks this task, or
	 * this task sees the signal on its way to user mode.
	 */
	uint64_t flags = process_registry_lock();

	process_get_current()->signal_mask = mask & ~SIGNAL_UNBLOCKABLE;
	process_registry_unlock(flags);
}

void do_signal(process_t *p, const struct sigcontext *interrupted)
{
	struct k_sigaction ka;
	siginfo_t info;
	int handled = 0;
	int sig;

	/*
	 * Linux exit_to_user_mode_loop(): every deliverable signal gets its
	 * frame now, each on top of the handler entry before it.
	 */
	while (signal_pending(p))
	{
		sig = get_signal(p, &info, &ka);
		if (!sig)
			continue;
		/* The interrupted call is settled once, by the first handler. */
		if (!interrupted && !handled)
			syscall_restart_or_eintr(&p->syscall_frame, 1,
						 (ka.flags & SA_RESTART) != 0);
		if (handle_signal(p, sig, &ka, &info,
					 handled ? NULL : interrupted))
			handled = 1;
	}
	if (handled)
		return;

	if (!interrupted)
		syscall_restart_or_eintr(&p->syscall_frame, 0, 0);
	if (p->restore_sigmask)
	{
		set_current_blocked(p->saved_sigmask);
		p->restore_sigmask = 0;
	}
}

int copy_siginfo_to_user(siginfo_t *to, const siginfo_t *from)
{
	uint8_t compat[COMPAT_SIGINFO_BYTES];

	if (!in_compat_syscall())
		return copy_to_user(to, from, sizeof(*from)) != 0 ? -EFAULT : 0;
	if (siginfo_to_compat((const uint8_t *)from, sizeof(*from), compat,
			      sizeof(compat)) < 0)
		return -EFAULT;
	return copy_to_user(to, compat, sizeof(compat)) != 0 ? -EFAULT : 0;
}

int copy_siginfo_from_user(siginfo_t *to, const siginfo_t *from)
{
	uint8_t compat[COMPAT_SIGINFO_BYTES];

	if (!in_compat_syscall())
		return copy_from_user(to, from, sizeof(*to)) != 0 ? -EFAULT : 0;
	if (copy_from_user(compat, from, sizeof(compat)) != 0)
		return -EFAULT;
	return siginfo_from_compat(compat, sizeof(compat), (uint8_t *)to,
				   sizeof(*to)) < 0 ? -EFAULT : 0;
}

int do_sigaltstack(const struct sigaltstack *ss, struct sigaltstack *old)
{
	process_t *p = process_get_current();
	const int on_stack = process_on_altstack(p, process_syscall_sp(p));

	if (old)
	{
		memset(old, 0, sizeof(*old));
		old->ss_sp = (void *)(uintptr_t)p->sas_ss_sp;
		old->ss_size = (size_t)p->sas_ss_size;
		if (p->sas_ss_size == 0)
			old->ss_flags = SS_DISABLE;
		else if (on_stack)
			old->ss_flags = SS_ONSTACK;
	}
	if (!ss)
		return 0;
	if (on_stack)
		return -EPERM;
	if (ss->ss_flags == SS_DISABLE)
	{
		p->sas_ss_sp = 0;
		p->sas_ss_size = 0;
		p->sas_ss_flags = SS_DISABLE;
		return 0;
	}
	if (ss->ss_flags != 0)
		return -EINVAL;
	if (ss->ss_size < MINSIGSTKSZ ||
	    (uint64_t)(uintptr_t)ss->ss_sp > UINT64_MAX - ss->ss_size)
		return -ENOMEM;
	p->sas_ss_sp = (uint64_t)(uintptr_t)ss->ss_sp;
	p->sas_ss_size = ss->ss_size;
	p->sas_ss_flags = 0;
	return 0;
}

int do_sigaction(int sig, const struct k_sigaction *act,
		 struct k_sigaction *old)
{
	process_t *self = process_get_current();
	struct k_sigaction *cur = &self->sighand->action[sig];
	uint64_t flags;

	if (act && act->handler != SIG_DFL && act->handler != SIG_IGN &&
	    self->mode == USER_MODE &&
	    !signal_code_addr_ok((const void *)act->handler))
		return -EFAULT;
	flags = process_registry_lock();
	if (old)
	{
		*old = *cur;
		old->flags &= UAPI_SA_FLAGS;
	}
	if (act)
	{
		*cur = *act;
		cur->flags &= UAPI_SA_FLAGS;
		if (in_compat_syscall())
			cur->flags |= SA_COMPAT_ABI;
		if (act->handler == SIG_IGN ||
		    (act->handler == SIG_DFL && signal_default_ignored(sig)))
			process_sighand_flush(self, sig);
	}
	process_registry_unlock(flags);
	return 0;
}

