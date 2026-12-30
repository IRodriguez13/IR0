/* SPDX-License-Identifier: GPL-3.0-only */
/** IR0 Kernel — ISA-neutral process lifecycle transitions. */

#include "process_internal.h"
#include <ir0/ptrace.h>

/* The wait status of @p when it ends with @code (exit << 8, or WTERMSIG). */
static int wait_status_word(const process_t *p, int code)
{
	if (p->exit_signal > 0)
		return (p->exit_signal & 0x7f) | (p->core_dumped ? 0x80 : 0);
	return (code & 0xff) << 8;
}

/*
 * Every exit (return, exit_group, fatal signal) publishes here. Nothing can
 * adopt the orphans of init, so its death stops the system as on Linux
 * (find_child_reaper), reporting the wait status it would have produced.
 * A zombie never runs again, whether it exits itself or a killer ends it
 * off-CPU: it is dead for the scheduler. Its stacks and scheduler reference
 * go in its own last finish_task_switch() or, ended off-CPU, in a reap once
 * it is off every CPU and runqueue.
 */
void process_lifecycle_publish_exit_locked(process_t *process, int code)
{
	process_mark_zombie(process);
	process->exit_code = process->exit_signal == 0 ? code : 0;
	process_task_dead(process);
}

void process_lifecycle_check_init_exit(const process_t *process, int code)
{
	char msg[48];

	if (process->task.pid != 1)
		return;
	snprintf(msg, sizeof(msg), "Attempted to kill init! exitcode=0x%08x",
		 (unsigned int)wait_status_word(process, code));
	panic(msg);
}

void process_lifecycle_publish_exit(process_t *process, int code)
{
	uint64_t flags;

	if (!process)
		return;
	process_lifecycle_check_init_exit(process, code);
	flags = process_registry_lock();
	process_lifecycle_publish_exit_locked(process, code);
	process_registry_unlock(flags);
}

int process_lifecycle_wait_status(const process_t *child)
{
	if (!child)
		return 0;
	return wait_status_word(child, child->exit_code);
}

int process_group_dead(const process_t *p)
{
	const process_t *t;

	for (t = process_list; t; t = t->next)
	{
		if (t->tgid == p->tgid && !process_is_zombie(t))
			return 0;
	}
	return 1;
}

int process_lifecycle_exit_reportable(const process_t *child)
{
	const process_t *t;

	if (!child || !process_is_zombie(child))
		return 0;
	if (child->task.pid != child->tgid)
		return 1;
	for (t = process_list; t; t = t->next)
	{
		if (t != child && t->tgid == child->tgid)
			return 0;
	}
	return 1;
}

int process_lifecycle_child_matches(const process_t *parent,
				    const process_t *child, pid_t wait_pid)
{
	if (!parent || !child)
		return 0;
	/*
	 * Threads are never children (Linux: only group leaders are); a
	 * tracee, thread or not, is waited for by its tracer.
	 */
	if (!ptrace_traced_by(child, parent->tgid) &&
	    (child->ppid != parent->tgid || child->task.pid != child->tgid))
		return 0;
	if (wait_pid == (pid_t)-1)
		return 1;
	if (wait_pid > 0)
		return child->task.pid == wait_pid;
	if (wait_pid == 0)
		return child->pgid == parent->pgid;
	return child->pgid == (pid_t)(-wait_pid);
}

void process_lifecycle_publish_reaped(process_t *process)
{
	process_mark_dead(process);
}

int process_lifecycle_prepare_reap(const process_t *process)
{
	if (!process)
		return -EINVAL;
	if (process->lifecycle == PROCESS_LIFECYCLE_DEAD)
		return -EALREADY;
	if (!process_is_zombie(process))
		return -EBUSY;
	return 0;
}
