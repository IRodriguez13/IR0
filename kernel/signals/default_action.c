/**
 * IR0 Kernel — Core system software
 * Copyright (C) 2026  Iván Rodriguez
 *
 * This file is part of the IR0 Operating System.
 * Distributed under the terms of the GNU General Public License v3.0.
 * See the LICENSE file in the project root for full license information.
 *
 * File: default_action.c
 * Description: Default-fatal signal delivery into process exit/zombie path.
 */

/* SPDX-License-Identifier: GPL-3.0-only */

#include <ir0/coredump.h>
#include <ir0/percpu.h>
#include <ir0/process.h>
#include <ir0/sched.h>
#include <ir0/signals.h>
#include <ir0/ktm/klog.h>

int process_signal_is_default_fatal(process_t *p, int sig)
{
	void (*handler)(int);

	if (!p)
		return 0;
	if (sig == SIGKILL)
		return 1;
	/*
	 * Signals whose default action is Term in signal(7) and that are
	 * killed here at send time when neither caught, ignored nor blocked.
	 * The task ends WIFSIGNALED with that signal, as on Linux; SIGPIPE is
	 * the one write(2) raises on a pipe or FIFO with no reader (pipe(7)).
	 * Core-action signals stay pending: the target dumps its own core in
	 * get_signal() (Linux do_coredump() runs in the dying task). The
	 * remaining Term signals are applied by get_signal() too.
	 */
	if (sig != SIGTERM && sig != SIGHUP && sig != SIGINT &&
	    sig != SIGUSR1 && sig != SIGUSR2 && sig != SIGALRM &&
	    sig != SIGPIPE)
		return 0;
	if (p->signal_ignored & SIGNAL_MASK(sig))
		return 0;
	/*
	 * A blocked signal stays pending (Linux): not fatal until unblocked.
	 * Nor is one rt_sigtimedwait waits for (real_blocked): it takes it.
	 */
	if ((p->signal_mask | p->real_blocked) & SIGNAL_MASK(sig))
		return 0;
	handler = p->sighand->handlers[sig];
	if (handler && handler != SIG_DFL && handler != SIG_IGN)
		return 0;
	return 1;
}

static void signal_kill_one(process_t *dying, int sig)
{
	process_pre_zombie_teardown(dying);

	dying->signal_pending &= ~SIGNAL_MASK(sig);
	dying->exit_signal = sig;
	process_lifecycle_publish_exit(dying, 0);
	sched_remove(dying);

#if IR0_DEBUG_PROC
	klog_debug_fmt("SIGNAL", "[SIGTERM_AUDIT] process_signal_default_kill pid=%x sig=%x wait_status=%x", (unsigned)((uint32_t)dying->task.pid), (unsigned)((uint32_t)sig), (unsigned)((uint32_t)process_child_wait_status_word(dying)));
#endif

	process_exit_notify(dying);
}

/*
 * signal_zap_other_threads - End every other thread of @p's group (Linux
 * zap_other_threads()): a fatal signal and exit_group(2) take the whole
 * process. The caller's own thread, when it is one of them, gets SIGKILL
 * pending and dies on its way back to user mode.
 */
void signal_zap_other_threads(process_t *p)
{
	process_t *t;
	process_t *next;

	if (!p)
		return;
	for (t = process_list; t; t = next)
	{
		next = t->next;
		if (t == p || t->tgid != p->tgid || process_is_zombie(t))
			continue;
		if (t == process_get_current())
		{
			t->signal_pending |= SIGNAL_MASK(SIGKILL);
			continue;
		}
		signal_kill_one(t, SIGKILL);
	}
}

void make_task_dead(int sig)
{
	process_t *self = process_get_current();

	self->signal_pending &= ~SIGNAL_MASK(sig);
	self->exit_signal = sig;
	signal_zap_other_threads(self);
	process_exit(0);
}

/*
 * Linux get_signal() -> do_coredump() -> do_group_exit(): the other threads
 * are zapped first, then a Core-action signal writes the core in the dying
 * task's own context; WCOREDUMP follows only when a core was started.
 */
void signal_exit_current(int sig)
{
	process_t *self = process_get_current();

	self->signal_pending &= ~SIGNAL_MASK(sig);
	self->exit_signal = sig;
	signal_zap_other_threads(self);
	if (sig_kernel_coredump(sig))
		self->core_dumped = (uint8_t)do_coredump(sig);
	process_exit(0);
}

int process_signal_default_kill(process_t *dying, int sig)
{
	if (!dying || dying->state == PROCESS_ZOMBIE)
		return 0;
	if (!process_signal_is_default_fatal(dying, sig))
		return 0;

	/*
	 * Self-terminate must use process_exit(): publish the zombie and schedule
	 * away. A dead task must never reach an ISA userspace-return path.
	 */
	if (dying == process_get_current())
	{
		/*
		 * Sent from a device interrupt (a timer of the tick): leave it
		 * pending. Exiting here would switch away inside the handler,
		 * before its end of interrupt; the interrupt exit delivers it
		 * instead (Linux irqentry_exit_to_user_mode()).
		 */
		if (cpu_local_irq_frame())
			return 0;
		signal_exit_current(sig);
	}

	signal_kill_one(dying, sig);
	signal_zap_other_threads(dying);
	return 1;
}
