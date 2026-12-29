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

#include "core.h"
#include <kernel/process/process_syscalls.h>
#include <errno.h>
#include <ir0/capability.h>
#include <ir0/compat.h>
#include <ir0/copy_user.h>
#include <ir0/time_user.h>
#include <ir0/cpu.h>
#include <ir0/mm_port.h>
#include <ir0/pid_namespace.h>
#include <ir0/process.h>
#include <ir0/sched.h>
#include <ir0/sysfs.h>
#include <ir0/timekeeping.h>
#include <ir0/user_namespace.h>
#include <linux/sched.h>
#include <linux/sched/types.h>

/* which values for setpriority(2)/getpriority(2) (Linux uapi/linux/resource.h). */
#define PRIO_PROCESS 0
#define PRIO_PGRP 1
#define PRIO_USER 2

/* The policy argument that keeps the one the task has (Linux). */
#define SETPARAM_POLICY (-1)
#define RT_PRIO_MAX 99
#define NICE_MIN (-20)
#define NICE_MAX 19
#define NSEC_PER_MSEC_L 1000000L

/*
 * Linux kernel/sys.c: @who selects one process (PRIO_PROCESS), a process
 * group (PRIO_PGRP) or a user's processes (PRIO_USER); 0 is the caller's.
 * A user is the one prio_user() gave.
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
		return p->uid == (uid_t)who;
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
	       ns_capable(p->user_ns, CAP_SYS_NICE);
}

/* Linux is_nice_reduction(): RLIMIT_NICE of @p lets it have @nice. */
static bool nice_allowed(const process_t *p, int nice)
{
	return (uint64_t)(20 - nice) <= p->rlimits[IR0_RLIMIT_NICE].rlim_cur;
}

/* Linux set_one_prio(): EPERM for a foreign task, EACCES to lower nice. */
static int set_one_prio(process_t *target, int prio)
{
	if (!sched_change_allowed(target))
		return -EPERM;
	/* Raising priority (lowering nice) is privileged, as in Linux. */
	if (prio < target->sched_nice && !nice_allowed(target, prio) &&
	    !capable(CAP_SYS_NICE))
		return -EACCES;
	if (!cap_safe_nice(target))
		return -EPERM;

	set_user_nice(target, prio);
	return 0;
}

/*
 * The user a program names with PRIO_USER, 0 for its own, as the kernel's id.
 * -ESRCH when its user namespace has no such user.
 */
static int prio_user(int *who)
{
	if (*who == 0)
		*who = (int)process_get_current()->uid;
	else
		*who = (int)make_kuid(current_user_ns(), (uint32_t)*who);
	return *who == -1 ? -ESRCH : 0;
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
	if (which == PRIO_USER && prio_user(&who) != 0)
		return -ESRCH;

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

/* The task @pid names, or the caller for 0, referenced; NULL if none. */
static process_t *sched_get_task(pid_t pid)
{
	return pid ? find_get_task_by_vpid(pid)
		   : find_get_task_by_pid(process_get_current()->task.pid);
}

/*
 * The task @pid names, referenced; 0 is the caller. To @set another one takes
 * its owner's euid or CAP_SYS_NICE.
 */
static process_t *sched_affinity_task(pid_t pid, int set, int64_t *err)
{
	process_t *p = sched_get_task(pid);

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
	/* The mask of the program is made of its longs. */
	const unsigned int word = (unsigned int)long_user_bytes();
	uint64_t online = sched_online_mask();
	uint64_t kmask;
	int64_t err;
	process_t *p __free(put_task) = NULL;

	if (!process_get_current())
		return -ESRCH;
	if ((uint64_t)len * 8 < (uint64_t)sys_devices_cpu_online_count() ||
	    (len & (word - 1)))
		return -EINVAL;
	p = sched_affinity_task(pid, 0, &err);
	if (!p)
		return err;
	kmask = p->cpu_affinity & online;
	if (len > sizeof(kmask))
		len = sizeof(kmask);
	return copy_to_user(mask, &kmask, len) != 0 ? -EFAULT : (int64_t)len;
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
	yield();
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
	if (which == PRIO_USER && prio_user(&who) != 0)
		return -ESRCH;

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

static bool rt_policy(int policy)
{
	return policy == SCHED_FIFO || policy == SCHED_RR;
}

/* SCHED_DEADLINE and SCHED_EXT are not implemented. */
static bool policy_valid(int policy)
{
	return rt_policy(policy) || policy == SCHED_NORMAL ||
	       policy == SCHED_BATCH || policy == SCHED_IDLE;
}

/*
 * Linux user_check_sched_setscheduler(): what the owner of @p may change with
 * the limits of @p. The rest is for CAP_SYS_NICE.
 */
static bool sched_set_allowed(const process_t *p, int policy,
			      const struct sched_attr *attr)
{
	uint64_t rtprio = p->rlimits[IR0_RLIMIT_RTPRIO].rlim_cur;

	if (!sched_change_allowed(p) || !cap_safe_nice(p))
		return false;
	if (capable(CAP_SYS_NICE))
		return true;
	if (p->sched_reset_on_fork &&
	    !(attr->sched_flags & SCHED_FLAG_RESET_ON_FORK))
		return false;
	if (rt_policy(policy))
	{
		if (policy != p->sched_policy && !rtprio)
			return false;
		return attr->sched_priority <= p->rt_priority ||
		       attr->sched_priority <= rtprio;
	}
	if (attr->sched_nice < p->sched_nice && !nice_allowed(p, attr->sched_nice))
		return false;
	return p->sched_policy != SCHED_IDLE || policy == SCHED_IDLE ||
	       nice_allowed(p, p->sched_nice);
}

/* Linux __sched_setscheduler(). @attr has the policy, or SETPARAM_POLICY. */
static int64_t do_sched_set(process_t *p, struct sched_attr *attr)
{
	int policy = (int)attr->sched_policy;

	if (policy == SETPARAM_POLICY)
	{
		policy = p->sched_policy;
		if (p->sched_reset_on_fork)
			attr->sched_flags |= SCHED_FLAG_RESET_ON_FORK;
	}
	else if (!policy_valid(policy))
	{
		return -EINVAL;
	}
	if (attr->sched_flags & ~(uint64_t)(SCHED_FLAG_RESET_ON_FORK | SCHED_FLAG_KEEP_ALL))
		return -EINVAL;
	if (attr->sched_priority > RT_PRIO_MAX ||
	    rt_policy(policy) != (attr->sched_priority != 0))
		return -EINVAL;
	if (!sched_set_allowed(p, policy, attr))
		return -EPERM;
	p->sched_reset_on_fork = (attr->sched_flags & SCHED_FLAG_RESET_ON_FORK) != 0;
	sched_set_policy(p, policy, (int)attr->sched_priority,
			 rt_policy(policy) ? p->sched_nice : attr->sched_nice);
	return 0;
}

static int64_t sched_set_param(pid_t pid, int policy, const struct sched_param *param)
{
	struct sched_attr attr = { 0 };
	int priority;
	process_t *p __free(put_task) = NULL;

	if (!param || pid < 0)
		return -EINVAL;
	if (copy_from_user(&priority, param, sizeof(priority)) != 0)
		return -EFAULT;
	p = sched_get_task(pid);
	if (!p)
		return -ESRCH;
	if (policy != SETPARAM_POLICY && (policy & SCHED_RESET_ON_FORK))
	{
		attr.sched_flags = SCHED_FLAG_RESET_ON_FORK;
		policy &= ~SCHED_RESET_ON_FORK;
	}
	attr.sched_policy = (uint32_t)policy;
	attr.sched_priority = (uint32_t)priority;
	attr.sched_nice = p->sched_nice;
	return do_sched_set(p, &attr);
}

int64_t sys_sched_setscheduler(pid_t pid, int policy, const struct sched_param *param)
{
	return policy < 0 ? -EINVAL : sched_set_param(pid, policy, param);
}

int64_t sys_sched_setparam(pid_t pid, const struct sched_param *param)
{
	return sched_set_param(pid, SETPARAM_POLICY, param);
}

int64_t sys_sched_getscheduler(pid_t pid)
{
	process_t *p __free(put_task) = NULL;

	if (pid < 0)
		return -EINVAL;
	p = sched_get_task(pid);
	if (!p)
		return -ESRCH;
	return p->sched_policy | (p->sched_reset_on_fork ? SCHED_RESET_ON_FORK : 0);
}

int64_t sys_sched_getparam(pid_t pid, struct sched_param *param)
{
	int priority;
	process_t *p __free(put_task) = NULL;

	if (!param || pid < 0)
		return -EINVAL;
	p = sched_get_task(pid);
	if (!p)
		return -ESRCH;
	priority = p->rt_priority;
	return copy_to_user(param, &priority, sizeof(priority)) != 0 ? -EFAULT : 0;
}

/*
 * sched_setattr(2). A structure smaller than the first version, or with
 * fields that this kernel does not know, is E2BIG, and then the program finds
 * the size to use in its size field.
 */
int64_t sys_sched_setattr(pid_t pid, struct sched_attr *uattr, unsigned int flags)
{
	struct sched_attr attr;
	uint32_t size;
	int ret;
	process_t *p __free(put_task) = NULL;

	if (!uattr || pid < 0 || flags)
		return -EINVAL;
	if (copy_from_user(&size, &uattr->size, sizeof(size)) != 0)
		return -EFAULT;
	if (!size)
		size = SCHED_ATTR_SIZE_VER0;
	ret = -E2BIG;
	if (size >= SCHED_ATTR_SIZE_VER0 && size <= IR0_MM_PAGE_SIZE)
		ret = copy_struct_from_user(&attr, sizeof(attr), uattr, size);
	if (ret == -E2BIG)
	{
		size = sizeof(attr);
		(void)copy_to_user(&uattr->size, &size, sizeof(size));
	}
	if (ret != 0)
		return ret;
	if ((int32_t)attr.sched_policy < 0)
		return -EINVAL;
	if (attr.sched_nice < NICE_MIN)
		attr.sched_nice = NICE_MIN;
	if (attr.sched_nice > NICE_MAX)
		attr.sched_nice = NICE_MAX;
	p = sched_get_task(pid);
	if (!p)
		return -ESRCH;
	if (attr.sched_flags & SCHED_FLAG_KEEP_POLICY)
		attr.sched_policy = (uint32_t)SETPARAM_POLICY;
	if (attr.sched_flags & SCHED_FLAG_KEEP_PARAMS)
	{
		attr.sched_priority = p->rt_priority;
		attr.sched_nice = p->sched_nice;
	}
	return do_sched_set(p, &attr);
}

/* sched_getattr(2): as much of the structure as fits in @usize bytes. */
int64_t sys_sched_getattr(pid_t pid, struct sched_attr *uattr, unsigned int usize,
			  unsigned int flags)
{
	struct sched_attr attr = { 0 };
	process_t *p __free(put_task) = NULL;

	if (!uattr || pid < 0 || flags || usize < SCHED_ATTR_SIZE_VER0 ||
	    usize > IR0_MM_PAGE_SIZE)
		return -EINVAL;
	p = sched_get_task(pid);
	if (!p)
		return -ESRCH;
	attr.size = usize < sizeof(attr) ? usize : sizeof(attr);
	attr.sched_policy = p->sched_policy;
	if (p->sched_reset_on_fork)
		attr.sched_flags = SCHED_FLAG_RESET_ON_FORK;
	if (rt_policy(p->sched_policy))
	{
		attr.sched_priority = p->rt_priority;
	}
	else
	{
		attr.sched_nice = p->sched_nice;
		attr.sched_runtime = SCHED_QUANTUM_MS * NSEC_PER_MSEC_L;
	}
	if (copy_to_user(uattr, &attr, attr.size) != 0 ||
	    clear_user((char *)uattr + attr.size, usize - attr.size) != 0)
		return -EFAULT;
	return 0;
}

int64_t sys_sched_get_priority_max(int policy)
{
	if (rt_policy(policy))
		return RT_PRIO_MAX;
	return policy_valid(policy) || policy == SCHED_DEADLINE ? 0 : -EINVAL;
}

int64_t sys_sched_get_priority_min(int policy)
{
	if (rt_policy(policy))
		return 1;
	return policy_valid(policy) || policy == SCHED_DEADLINE ? 0 : -EINVAL;
}

/* sched_rr_get_interval(2): the turn of a task; an SCHED_FIFO one has none. */
int64_t sys_sched_rr_get_interval(pid_t pid, struct timespec *interval)
{
	struct timespec ts = { 0 };
	uint64_t turn = 0;
	process_t *p __free(put_task) = NULL;

	if (pid < 0)
		return -EINVAL;
	p = sched_get_task(pid);
	if (!p)
		return -ESRCH;
	if (p->sched_policy == SCHED_RR)
		turn = rr_timeslice() * TICK_NSEC;
	else if (p->sched_policy != SCHED_FIFO)
		turn = SCHED_QUANTUM_MS * NSEC_PER_MSEC_L;
	ts.tv_sec = (time_t)(turn / NSEC_PER_SEC);
	ts.tv_nsec = (long)(turn % NSEC_PER_SEC);
	return put_timespec64(&ts, interval) != 0 ? -EFAULT : 0;
}
