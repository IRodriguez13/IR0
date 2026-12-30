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
#include <ir0/process.h>
#include <ir0/sched.h>
#include <ir0/signals.h>

/*
 * Every other thread of @p's group dies on its own way back to user mode
 * (Linux zap_other_threads()): SIGKILL becomes pending and ends its sleep.
 * Nobody tears down another task, which may be running on another CPU or
 * hold a lock or a buffer in the syscall it sleeps in. A leader that ended
 * before its group reports the group's end. Registry lock held.
 */
void signal_zap_other_threads(process_t *p)
{
	process_t *t;

	for (t = process_list; t; t = t->next)
	{
		if (t == p || t->tgid != p->tgid)
			continue;
		if (!process_is_zombie(t))
			signal_kill_thread(t);
		else if (t->task.pid == t->tgid)
		{
			t->exit_signal = p->signal->group_exit_sig;
			t->exit_code = p->signal->group_exit_code;
		}
	}
}

/* The first end of the group is the one wait(2) reports. */
static void signal_group_exit_set(struct signal_struct *signal, int sig,
				  int code)
{
	if (signal->group_exit)
		return;
	signal->group_exit = 1;
	signal->group_exit_sig = sig;
	signal->group_exit_code = code;
}

void signal_group_kill(process_t *p, int sig)
{
	signal_group_exit_set(p->signal, sig, 0);
	signal_zap_other_threads(p);
	signal_kill_thread(p);
}

/*
 * The current task ends its group: by @sig, or with @code when it is 0; the
 * threads that end leave their registers in @core, if there is one. Returns
 * whether it was the first to.
 */
static int signal_group_exit_current(int sig, int code, struct core_state *core)
{
	process_t *self = process_get_current();
	uint64_t flags = process_registry_lock();
	const process_t *exec = self->signal->group_exec_task;
	int first = 0;

	/* Ended by a thread's execve(2): only this thread goes. */
	if (!exec || exec == self || self->signal->group_exit)
	{
		first = !self->signal->group_exit;
		signal_group_exit_set(self->signal, sig, code);
		if (first)
			self->signal->core_state = core;
		signal_zap_other_threads(self);
	}
	process_registry_unlock(flags);
	return first;
}

void do_group_exit(int code)
{
	signal_group_exit_current(0, code, NULL);
	process_exit(code);
}

void make_task_dead(int sig)
{
	signal_group_exit_current(sig, 0, NULL);
	process_exit(0);
}

/*
 * Linux get_signal() -> do_coredump() -> do_group_exit(): the thread whose
 * Core-action signal ends the group writes the core in its own context, when
 * the other threads have ended and the address space is at rest. WCOREDUMP
 * follows only when a core was started.
 */
void signal_exit_current(int sig)
{
	process_t *self = process_get_current();
	struct core_state core = { .sig = sig };
	const int wanted = coredump_wanted(self, sig);
	process_t *leader;
	uint64_t flags;
	int dumped;

	if (signal_group_exit_current(sig, 0, wanted ? &core : NULL) && wanted)
	{
		flags = process_registry_lock();
		self->signal->group_exec_task = self;
		while (process_wait_for_threads(self, 0, &flags))
			;
		self->signal->group_exec_task = NULL;
		self->signal->core_state = NULL;
		process_registry_unlock(flags);
		dumped = do_coredump(&core);
		/* The leader, ended or not, is whom wait(2) reports. */
		flags = process_registry_lock();
		leader = find_task_by_pid(self->tgid);
		leader->core_dumped = (uint8_t)dumped;
		process_registry_unlock(flags);
	}
	process_exit(0);
}
