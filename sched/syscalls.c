/**
 * IR0 Kernel — Core system software
 * Copyright (C) 2026  Iván Rodriguez
 *
 * This file is part of the IR0 Operating System.
 * Distributed under the terms of the GNU General Public License v3.0.
 * See the LICENSE file in the project root for full license information.
 *
 * File: syscalls.c
 * Description: The system calls that read and set how a task is scheduled
 *              (Linux kernel/sched/syscalls.c).
 */

/* SPDX-License-Identifier: GPL-3.0-only */

#include <kernel/process/process_syscalls.h>
#include <errno.h>
#include <ir0/capability.h>
#include <ir0/copy_user.h>
#include <ir0/cpu.h>
#include <ir0/pid_namespace.h>
#include <ir0/process.h>
#include <ir0/sched.h>
#include <ir0/sysfs.h>

/* which values for setpriority(2)/getpriority(2) (Linux uapi/linux/resource.h). */
#define PRIO_PROCESS 0
#define PRIO_PGRP 1
#define PRIO_USER 2

/*
 * Linux kernel/sys.c: @who selects one process (PRIO_PROCESS), a process
 * group (PRIO_PGRP) or a user's processes (PRIO_USER); 0 is the caller's.
 */
static int prio_who_matches(const process_t *p, int which, int who)
{
	if (process_is_zombie(p))
		return 0;
	switch (which)
	{
	/* Numbers of the caller's pid namespace (Linux find_vpid()). */
	case PRIO_PROCESS:
		return who ? task_pid_vnr(p) == (pid_t)who
			   : p == process_get_current();
	case PRIO_PGRP:
		return who ? pid_vnr_locked(p->pgid) == (pid_t)who
			   : p->pgid == process_get_current()->pgid;
	default:
		return p->uid == (uid_t)(who ? who : (int)process_get_current()->uid);
	}
}

/*
 * May the caller change how @p is scheduled? Its own user's tasks, or any
 * with CAP_SYS_NICE (Linux cred_ids_allow_sched()).
 */
static bool sched_change_allowed(const process_t *p)
{
	const process_t *self = process_get_current();

	return self->euid == p->euid || self->euid == p->uid ||
	       capable(CAP_SYS_NICE);
}

/* Linux set_one_prio(): EPERM for a foreign task, EACCES to lower nice. */
static int set_one_prio(process_t *target, int prio)
{
	if (!sched_change_allowed(target))
		return -EPERM;
	/* Raising priority (lowering nice) is privileged, as in Linux. */
	if (prio < target->sched_nice && !capable(CAP_SYS_NICE))
		return -EACCES;
	if (!cap_safe_nice(target))
		return -EPERM;

	set_user_nice(target, prio);
	return 0;
}

/* setpriority(2): every process @which/@who selects; ESRCH if none. */
int64_t sys_setpriority(int which, int who, int prio)
{
	process_t *p;
	uint64_t flags;
	int error = -ESRCH;
	int rc;

	if (!process_get_current())
		return -ESRCH;
	if (which != PRIO_PROCESS && which != PRIO_PGRP && which != PRIO_USER)
		return -EINVAL;

	if (prio < -20)
		prio = -20;
	if (prio > 19)
		prio = 19;

	flags = process_registry_lock();
	for (p = process_list; p; p = p->next)
	{
		if (!prio_who_matches(p, which, who))
			continue;
		rc = set_one_prio(p, prio);
		if (error == -ESRCH || rc != 0)
			error = rc;
	}
	process_registry_unlock(flags);
	return error;
}

/*
 * The CPUs tasks may run on (Linux cpu_active_mask), one bit each in a
 * single word: nr_cpu_ids is at most 64 here, so cpumask_size() is 8.
 */
static uint64_t sched_online_mask(void)
{
	int n = sys_devices_cpu_online_count();

	if (n <= 0)
		n = 1;
	return n >= 64 ? ~0ULL : (1ULL << n) - 1;
}

/*
 * The task @pid names, referenced; 0 is the caller. To @set another one takes
 * its owner's euid or CAP_SYS_NICE.
 */
static process_t *sched_affinity_task(pid_t pid, int set, int64_t *err)
{
	process_t *p = pid ? find_get_task_by_vpid(pid)
			   : find_get_task_by_pid(process_get_current()->task.pid);

	*err = 0;
	if (!p)
	{
		*err = -ESRCH;
		return NULL;
	}
	if (set && !(sched_change_allowed(p) && cap_safe_nice(p)))
	{
		put_task_struct(p);
		*err = -EPERM;
		return NULL;
	}
	return p;
}

/*
 * sched_getaffinity(2): Linux returns the bytes written, min(len,
 * cpumask_size()); a len below nr_cpu_ids bits or not a multiple of a
 * long is EINVAL.
 */
int64_t sys_sched_getaffinity(pid_t pid, unsigned int len, void *mask)
{
	uint64_t online = sched_online_mask();
	uint64_t kmask;
	int64_t err;
	process_t *p __free(put_task) = NULL;

	if (!process_get_current())
		return -ESRCH;
	if ((uint64_t)len * 8 < (uint64_t)sys_devices_cpu_online_count() ||
	    (len & (sizeof(uint64_t) - 1)))
		return -EINVAL;
	p = sched_affinity_task(pid, 0, &err);
	if (!p)
		return err;
	kmask = p->cpu_affinity & online;
	if (copy_to_user(mask, &kmask, sizeof(kmask)) != 0)
		return -EFAULT;
	return (int64_t)sizeof(kmask);
}

/*
 * sched_setaffinity(2): bits past cpumask_size() are ignored and a short
 * mask is zero-filled; a mask with no online CPU is EINVAL.
 */
int64_t sys_sched_setaffinity(pid_t pid, unsigned int len, const void *mask)
{
	uint64_t kmask = 0;
	int64_t err;
	process_t *p __free(put_task) = NULL;

	if (!process_get_current())
		return -ESRCH;
	if (copy_from_user(&kmask, mask,
			   len < sizeof(kmask) ? len : sizeof(kmask)) != 0)
		return -EFAULT;
	p = sched_affinity_task(pid, 1, &err);
	if (!p)
		return err;
	if (!(kmask & sched_online_mask()))
		return -EINVAL;
	/*
	 * A started WebAssembly task cannot move. A mask that drops the CPU
	 * it is on would leave it nowhere it may run.
	 */
	{
		int only = task_only_cpu(p);

		if (only >= 0 && !(kmask & (1ULL << only)))
			return -EINVAL;
	}
	set_cpus_allowed(p, kmask);
	/* Linux: the caller is on one of its CPUs when the call returns. */
	if (p == process_get_current() && !(kmask >> cpu_id() & 1U))
		schedule();
	return 0;
}

/*
 * getcpu(2): the CPU and the NUMA node the caller runs on, where asked for
 * (Linux kernel/sys.c). One node; the third argument is unused since 2.6.24.
 */
int64_t sys_getcpu(unsigned int *cpup, unsigned int *nodep, void *unused)
{
	unsigned int cpu = cpu_id();
	unsigned int node = 0;

	(void)unused;
	if (cpup && copy_to_user(cpup, &cpu, sizeof(cpu)) != 0)
		return -EFAULT;
	if (nodep && copy_to_user(nodep, &node, sizeof(node)) != 0)
		return -EFAULT;
	return 0;
}

/* sched_yield(2): let every other runnable task run first; never fails. */
int64_t sys_sched_yield(void)
{
	if (!process_get_current())
		return -ESRCH;
	schedule();
	return 0;
}

/*
 * getpriority(2). The raw syscall returns the nice value biased by 20 so a
 * legitimate negative nice is not mistaken for an error code; the libc
 * undoes the bias (Linux kernel/sys.c).
 */
int64_t sys_getpriority(int which, int who)
{
	process_t *p;
	uint64_t flags;
	int64_t best = -ESRCH;

	if (!process_get_current())
		return -ESRCH;
	if (which != PRIO_PROCESS && which != PRIO_PGRP && which != PRIO_USER)
		return -EINVAL;

	/* The highest priority (lowest nice) among the matches. */
	flags = process_registry_lock();
	for (p = process_list; p; p = p->next)
	{
		if (!prio_who_matches(p, which, who))
			continue;
		if (20 - (int)p->sched_nice > best)
			best = 20 - (int)p->sched_nice;
	}
	process_registry_unlock(flags);
	return best;
}
