/* SPDX-License-Identifier: GPL-3.0-only */
/* Single owner for the architecture-neutral process registry state. */

#include "process_internal.h"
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
	last_pid = 0;
	process_registry_unlock(irq_flags);
}

/* Tasks created since boot, threads included (Linux total_forks). */
static unsigned long total_forks;

unsigned long process_total_forks(void)
{
	return total_forks;
}

void process_registry_insert(process_t *process)
{
	uint64_t irq_flags;

	if (!process)
		return;
	irq_flags = process_registry_lock();
	process->next = process_list;
	process_list = process;
	total_forks++;
	process_registry_unlock(irq_flags);
}

process_t *process_find_child_of(pid_t ppid)
{
	process_t *proc;
	uint64_t irq_flags = process_registry_lock();

	for (proc = process_list; proc; proc = proc->next)
	{
		if (proc->ppid == ppid &&
		    proc->lifecycle == PROCESS_LIFECYCLE_ALIVE)
		{
			process_registry_unlock(irq_flags);
			return proc;
		}
	}
	process_registry_unlock(irq_flags);
	return NULL;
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
		    proc->sid == pid)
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
	pid_t pid = last_pid + 1;
	pid_t tries;

	for (tries = 0; tries < max; tries++, pid++)
	{
		if (pid >= max || pid < min)
			pid = min;
		if (!pid_in_use(pid))
		{
			last_pid = pid;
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

int process_remove_from_list(process_t *target)
{
	process_t *scan;
	process_t *prev;
	uint64_t irq_flags;

	if (!target)
		return -EINVAL;
	irq_flags = process_registry_lock();
	prev = NULL;
	for (scan = process_list; scan; scan = scan->next)
	{
		if (scan != target)
		{
			prev = scan;
			continue;
		}
		if (prev)
			prev->next = scan->next;
		else
			process_list = scan->next;
		scan->next = NULL;
		process_registry_unlock(irq_flags);
		return 0;
	}
	process_registry_unlock(irq_flags);
	return -ENOENT;
}
