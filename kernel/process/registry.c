/* SPDX-License-Identifier: GPL-3.0-only */
/* Single owner for the architecture-neutral process registry state. */

#include "process_internal.h"
#include <ir0/cgroup.h>
#include <ir0/percpu.h>

process_t *process_list;

/*
 * Linux kernel/pid.c: pids are handed out cyclically below pid_max. The
 * cursor is the last pid handed out; after a wrap the search starts again
 * at RESERVED_PIDS, so the low pids of the boot tasks are not reused.
 */
int pid_max = PID_MAX_DEFAULT;
static pid_t last_pid = 1;

/* The only writer of current: this CPU's current_task (Linux per-CPU current). */
void process_set_current(process_t *process)
{
	cpu_local_set_current_task(process ? &process->task : NULL);
}

void process_registry_reset(void)
{
	uint64_t irq_flags = process_registry_lock();

	process_list = NULL;
	/* Pid 1 is init's: tasks made before it start at 2. */
	last_pid = 1;
	process_registry_unlock(irq_flags);
}

/* Tasks created since boot, threads included (Linux total_forks). */
static unsigned long total_forks;

unsigned long process_total_forks(void)
{
	return total_forks;
}

void process_link(process_t *process)
{
	process->next = process_list;
	process_list = process;
	total_forks++;
	cgroup_fork(process->task.pid, process->tgid, process->parent_tid);
}

void process_registry_insert(process_t *process)
{
	uint64_t irq_flags;

	if (!process)
		return;
	irq_flags = process_registry_lock();
	process_link(process);
	process_registry_unlock(irq_flags);
}

/*
 * Is @pid taken? A task holds its pid until it is reaped, and a process
 * group or a session holds the pid of its leader while any member lives
 * (Linux: the struct pid stays attached to PIDTYPE_PGID/PIDTYPE_SID).
 * Called with the registry lock held.
 */
static int pid_in_use(pid_t pid)
{
	const process_t *proc;

	for (proc = process_list; proc; proc = proc->next)
	{
		if (proc->task.pid == pid || proc->pgid == pid ||
		    proc->sid == pid || proc->fork_pid == pid)
			return 1;
	}
	return 0;
}

/*
 * Linux alloc_pid(): the next free pid after the cursor, below pid_max.
 * Past pid_max the search wraps to RESERVED_PIDS (to 1 while the cursor
 * has not passed it yet). -EAGAIN when every pid in the range is taken.
 */
pid_t process_get_next_pid(void)
{
	uint64_t irq_flags = process_registry_lock();
	pid_t max = (pid_t)pid_max;
	pid_t min = last_pid >= RESERVED_PIDS ? RESERVED_PIDS : 1;
	process_t *cur = process_get_current();
	pid_t pid = last_pid + 1;
	pid_t tries;

	for (tries = 0; tries < max; tries++, pid++)
	{
		if (pid >= max || pid < min)
			pid = min;
		if (!pid_in_use(pid))
		{
			last_pid = pid;
			if (cur)
			{
				cur->fork_pid = pid;
				cur->fork_delayed = 0;
			}
			process_registry_unlock(irq_flags);
			return pid;
		}
	}
	process_registry_unlock(irq_flags);
	return -EAGAIN;
}

pid_t process_last_assigned_pid(void)
{
	uint64_t irq_flags = process_registry_lock();
	pid_t last = last_pid;

	process_registry_unlock(irq_flags);
	return last;
}

void process_prepare_pid1_for_init(void)
{
	uint64_t irq_flags;
	process_t *proc;

	irq_flags = process_registry_lock();
	for (proc = process_list; proc; proc = proc->next)
	{
		if (proc->task.pid == 1)
		{
			process_registry_unlock(irq_flags);
			return;
		}
	}
	last_pid = 0;
	process_registry_unlock(irq_flags);
}

int process_unlink(process_t *target)
{
	process_t **link;

	for (link = &process_list; *link; link = &(*link)->next)
	{
		if (*link != target)
			continue;
		*link = target->next;
		target->next = NULL;
		/* A fork undone after its publication never reaches exit. */
		cgroup_exit(target->task.pid);
		return 0;
	}
	return -ENOENT;
}

int process_remove_from_list(process_t *target)
{
	uint64_t irq_flags;
	int ret;

	if (!target)
		return -EINVAL;
	irq_flags = process_registry_lock();
	ret = process_unlink(target);
	process_registry_unlock(irq_flags);
	return ret;
}
