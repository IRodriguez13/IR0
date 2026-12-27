/**
 * IR0 Kernel — Core system software
 * Copyright (C) 2026  Iván Rodriguez
 *
 * This file is part of the IR0 Operating System.
 * Distributed under the terms of the GNU General Public License v3.0.
 * See the LICENSE file in the project root for full license information.
 *
 * File: syscalls.c
 * Description: process/credential/signal syscall helpers
 */

/* SPDX-License-Identifier: GPL-3.0-only */

#include "process_syscalls.h"
#include <string.h>
#include <ir0/acpi_pm.h>
#include <asm/pgtable.h>
#include <ir0/tls.h>
#include <ir0/clock.h>
#include <ir0/clone.h>
#include <ir0/cgroup.h>
#include <ir0/copy_user.h>
#include <linux/resource.h>
#include <ir0/cpu.h>
#include <ir0/cred.h>
#include <ir0/kexec.h>
#include <ir0/nsproxy.h>
#include <ir0/pid_namespace.h>
#include <ir0/file.h>
#include <ir0/pidfd.h>
#include <ir0/capability.h>
#include <ir0/mm_port.h>
#include <ir0/ktm/klog.h>
#include <ir0/oops.h>
#include <ir0/power_manag.h>
#include <ir0/sched.h>
#include <ir0/sysfs.h>
#include <ir0/wait_status.h>

/*
 * Linux clone3(): the clone(2) flags (CLONE_LEGACY_FLAGS), two bits it
 * keeps for itself, and how many pids set_tid may name (MAX_PID_NS_LEVEL).
 */
#define CLONE3_LEGACY_FLAGS 0xffffffffULL
#define CLONE3_DETACHED (1ULL << 22)
#define CLONE3_NEWTIME 0x00000080ULL
#define CLONE3_MAX_SET_TID 32
#define ARCH_SET_FS 0x1002
#define ARCH_GET_FS 0x1003

_Static_assert(offsetof(siginfo_t, _sifields) == 16,
	       "waitid si_pid is the siginfo union");

/* prctl(2) options (Linux include/uapi/linux/prctl.h) */
#define PR_SET_PDEATHSIG 1
#define PR_GET_PDEATHSIG 2
#define PR_GET_DUMPABLE 3
#define PR_SET_DUMPABLE 4
#define PR_SET_NAME 15
#define PR_SET_TIMERSLACK 29
#define PR_GET_TIMERSLACK 30
#define PR_GET_NAME 16
#define PR_SET_CHILD_SUBREAPER 36
#define PR_GET_CHILD_SUBREAPER 37
#define PR_SET_NO_NEW_PRIVS 38
#define PR_GET_NO_NEW_PRIVS 39

/* Credentials, supplementary groups, and Linux setreuid/setresuid ABI. */

int64_t sys_getgroups(int size, gid_t *list)
{
	uint8_t n;
	int i;

	if (!process_get_current())
		return -ESRCH;

	n = process_get_current()->ngroups;

	if (size == 0)
		return (int64_t)n;

	if (!list || size < 0)
		return -EINVAL;
	if (size < (int)n)
		return -EINVAL;

	for (i = 0; i < (int)n; i++)
	{
		gid_t g = process_get_current()->groups[i];
		if (copy_to_user(&list[i], &g, sizeof(g)) != 0)
			return -EFAULT;
	}
	return (int64_t)n;
}

int64_t sys_setgroups(size_t size, const gid_t *list)
{
	gid_t groups[IR0_NGROUPS_MAX];
	size_t i;

	if (!process_get_current())
		return -ESRCH;
	/* Linux may_setgroups(): CAP_SETGID, not euid 0. */
	if (!capable(CAP_SETGID))
		return -EPERM;
	if (size > IR0_NGROUPS_MAX)
		return -EINVAL;
	/* Copy the whole list first: a fault part-way must change nothing. */
	if (size > 0 && copy_from_user(groups, list, size * sizeof(gid_t)) != 0)
		return -EFAULT;
	/* Linux groups_from_user: (gid_t)-1 is not a valid group. */
	for (i = 0; i < size; i++)
	{
		if (groups[i] == (gid_t)-1)
			return -EINVAL;
	}

	for (i = 0; i < size; i++)
		process_get_current()->groups[i] = groups[i];
	process_get_current()->ngroups = (uint8_t)size;
	return 0;
}

static int cred_copy_out_u32(void *uptr, uint32_t value)
{
	if (!uptr)
		return 0;
	if (copy_to_user(uptr, &value, sizeof(value)) != 0)
		return -EFAULT;
	return 0;
}

static void process_cred_load_uid(const process_t *p, ir0_cred_id_triplet_t *ids)
{
	ids->real = p->uid;
	ids->effective = p->euid;
	ids->saved = p->suid;
}

/* Commit new uids; the capability sets follow (cap_task_fix_setuid()). */
static void process_cred_store_uid(process_t *p, const ir0_cred_id_triplet_t *ids)
{
	uint32_t old_uid = p->uid;
	uint32_t old_euid = p->euid;
	uint32_t old_suid = p->suid;

	p->uid = ids->real;
	p->euid = ids->effective;
	p->suid = ids->saved;
	cap_task_fix_setuid(p, old_uid, old_euid, old_suid);
}

static void process_cred_load_gid(const process_t *p, ir0_cred_id_triplet_t *ids)
{
	ids->real = p->gid;
	ids->effective = p->egid;
	ids->saved = p->sgid;
}

static void process_cred_store_gid(process_t *p, const ir0_cred_id_triplet_t *ids)
{
	p->gid = ids->real;
	p->egid = ids->effective;
	p->sgid = ids->saved;
}

int64_t sys_setreuid(uid_t ruid, uid_t euid)
{
	ir0_cred_id_triplet_t ids;
	int ret;

	if (!process_get_current())
		return -ESRCH;

	process_cred_load_uid(process_get_current(), &ids);
	ret = ir0_cred_setreid(&ids, (uint32_t)ruid, (uint32_t)euid,
			       capable(CAP_SETUID));
	if (ret < 0)
		return ret;
	process_cred_store_uid(process_get_current(), &ids);
	return 0;
}

int64_t sys_setregid(gid_t rgid, gid_t egid)
{
	ir0_cred_id_triplet_t ids;
	int ret;

	if (!process_get_current())
		return -ESRCH;

	process_cred_load_gid(process_get_current(), &ids);
	ret = ir0_cred_setreid(&ids, (uint32_t)rgid, (uint32_t)egid,
			       capable(CAP_SETGID));
	if (ret < 0)
		return ret;
	process_cred_store_gid(process_get_current(), &ids);
	return 0;
}

int64_t sys_setresuid(uid_t ruid, uid_t euid, uid_t suid)
{
	ir0_cred_id_triplet_t ids;
	int ret;

	if (!process_get_current())
		return -ESRCH;

	process_cred_load_uid(process_get_current(), &ids);
	ret = ir0_cred_setresid(&ids, (uint32_t)ruid, (uint32_t)euid,
				(uint32_t)suid, capable(CAP_SETUID));
	if (ret < 0)
		return ret;
	process_cred_store_uid(process_get_current(), &ids);
	return 0;
}

int64_t sys_getresuid(uid_t *ruid, uid_t *euid, uid_t *suid)
{
	uid_t u;
	uid_t eu;
	uid_t su;
	int ret;

	if (!process_get_current())
		return -ESRCH;

	u = (uid_t)process_get_current()->uid;
	eu = (uid_t)process_get_current()->euid;
	su = (uid_t)process_get_current()->suid;

	ret = cred_copy_out_u32(ruid, u);
	if (ret < 0)
		return ret;
	ret = cred_copy_out_u32(euid, eu);
	if (ret < 0)
		return ret;
	return cred_copy_out_u32(suid, su);
}

int64_t sys_setresgid(gid_t rgid, gid_t egid, gid_t sgid)
{
	ir0_cred_id_triplet_t ids;
	int ret;

	if (!process_get_current())
		return -ESRCH;

	process_cred_load_gid(process_get_current(), &ids);
	ret = ir0_cred_setresid(&ids, (uint32_t)rgid, (uint32_t)egid,
				(uint32_t)sgid, capable(CAP_SETGID));
	if (ret < 0)
		return ret;
	process_cred_store_gid(process_get_current(), &ids);
	return 0;
}

int64_t sys_getresgid(gid_t *rgid, gid_t *egid, gid_t *sgid)
{
	gid_t g;
	gid_t eg;
	gid_t sg;
	int ret;

	if (!process_get_current())
		return -ESRCH;

	g = (gid_t)process_get_current()->gid;
	eg = (gid_t)process_get_current()->egid;
	sg = (gid_t)process_get_current()->sgid;

	ret = cred_copy_out_u32(rgid, g);
	if (ret < 0)
		return ret;
	ret = cred_copy_out_u32(egid, eg);
	if (ret < 0)
		return ret;
	return cred_copy_out_u32(sgid, sg);
}

/* Session, process group, personality, and nice. */

int64_t sys_setsid(void)
{
	process_t *t;
	pid_t pid;
	uint64_t flags;

	if (!process_get_current())
		return -ESRCH;

	pid = process_get_current()->tgid;
	/* Already a session leader. */
	if (process_get_current()->sid == pid)
		return -EPERM;

	flags = process_registry_lock();
	for (t = process_list; t; t = t->next)
	{
		if (t->tgid != pid)
			continue;
		t->sid = pid;
		t->pgid = pid;
	}
	process_registry_unlock(flags);
	return (int64_t)pid;
}

int64_t sys_getsid(pid_t pid)
{
	process_t *target;
	uint64_t flags;
	int64_t ret = -ESRCH;

	if (!process_get_current())
		return -ESRCH;
	flags = process_registry_lock();
	target = pid ? find_task_by_vpid(pid) : process_get_current();
	if (target)
		ret = pid_vnr_locked(target->sid);
	process_registry_unlock(flags);
	return ret;
}

/*
 * personality(2) (Linux kernel/exec_domain.c): any persona is stored and
 * 0xffffffff only queries. PER_LINUX32 makes uname(2) report a 32-bit
 * machine and UNAME26 a 2.6 release; the other bits change nothing here.
 */
#define PERSONALITY_QUERY 0xffffffffu

int64_t sys_personality(unsigned long persona)
{
	uint32_t old;

	if (!process_get_current())
		return -ESRCH;

	old = process_get_current()->personality;
	if ((uint32_t)persona != PERSONALITY_QUERY)
		process_get_current()->personality = (uint32_t)persona;
	return (int64_t)old;
}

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
 * getpriority(2). The raw syscall returns the nice value biased by 20 so a
 * legitimate negative nice is not mistaken for an error code; the libc
 * undoes the bias (Linux kernel/sys.c).
 */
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
		int only = arch_task_only_cpu(p);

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

int64_t sys_getpgid(pid_t pid)
{
	process_t *target;
	uint64_t flags;
	int64_t ret = -ESRCH;

	if (!process_get_current())
		return -ESRCH;
	flags = process_registry_lock();
	target = pid ? find_task_by_vpid(pid) : process_get_current();
	if (target)
		ret = pid_vnr_locked(target->pgid);
	process_registry_unlock(flags);
	return ret;
}

/* getpgrp(2): the caller's process group, which it always has (getpgid(0)). */
int64_t sys_getpgrp(void)
{
	return sys_getpgid(0);
}

/* setpgid(2) for process @pid of the caller @self; registry lock held. */
static int64_t do_setpgid(pid_t self, pid_t pid, pid_t pgid)
{
	process_t *target;
	process_t *t;

	target = find_task_by_pid(pid);
	if (!target)
		return -ESRCH;

	if (target->task.pid != target->tgid)
		return -EINVAL;

	/* Only self or a direct child in the same session. */
	if (target->tgid != self)
	{
		if (target->ppid != self)
			return -ESRCH;
		if (target->sid != process_get_current()->sid)
			return -EPERM;
		if (target->did_exec)
			return -EACCES;
	}

	if (pgid == 0)
		pgid = target->task.pid;

	/* Session leaders cannot leave their process group. */
	if (target->sid == target->task.pid && pgid != target->task.pid)
		return -EPERM;

	/* pgid must be an existing group in the same session, or create own. */
	if (pgid != target->task.pid)
	{
		process_t *scan;
		int found = 0;

		for (scan = process_list; scan; scan = scan->next)
		{
			if (scan->pgid == pgid && scan->sid == target->sid)
			{
				found = 1;
				break;
			}
		}
		if (!found)
			return -EPERM;
	}

	for (t = process_list; t; t = t->next)
	{
		if (t->tgid == target->tgid)
			t->pgid = pgid;
	}
	return 0;
}

int64_t sys_setpgid(pid_t pid, pid_t pgid)
{
	uint64_t flags;
	int64_t ret;
	pid_t self;

	if (!process_get_current())
		return -ESRCH;

	self = process_get_current()->tgid;
	if (pgid < 0)
		return -EINVAL;
	flags = process_registry_lock();
	/* The caller's numbers, of its pid namespace, to the kernel's. */
	ret = 0;
	if (pid && !(pid = pid_from_vnr_locked(pid)))
		ret = -ESRCH;
	if (ret == 0 && pgid && !(pgid = pid_from_vnr_locked(pgid)))
		ret = -EPERM;
	if (ret == 0)
		ret = do_setpgid(self, pid ? pid : self, pgid);
	process_registry_unlock(flags);
	return ret;
}

/* Exit, reboot, and identity getters/setters. */

int64_t sys_exit(int exit_code)
{
  if (!process_get_current())
    return -ESRCH;

  /* Use process_exit() for complete cleanup:
   * - Reparents children to init
   * - Reaps zombie children
   * - Sends SIGCHLD to parent
   * - Removes from scheduler
   * - Switches to another process
   * This function never returns */
  process_exit(exit_code);

  /* Should never reach here - process_exit() switches context */
  panicex("sys_exit: process_exit() returned (should not happen)", RUNNING_OUT_PROCESS, __FILE__, __LINE__, __func__);
  return 0;
}

/* exit_group(2): every thread of the group ends (Linux do_group_exit()). */
int64_t sys_exit_group(int exit_code)
{
  if (process_get_current())
    do_group_exit(exit_code);
  return sys_exit(exit_code);
}

int64_t sys_reboot(int magic1, int magic2, unsigned int cmd, void *arg)
{
	int ret;

	(void)arg;

	if (!capable(CAP_SYS_BOOT))
		return -EPERM;

	if (magic1 != (int)LINUX_REBOOT_MAGIC1 ||
	    (magic2 != (int)LINUX_REBOOT_MAGIC2 &&
	     magic2 != (int)LINUX_REBOOT_MAGIC2A &&
	     magic2 != (int)LINUX_REBOOT_MAGIC2B &&
	     magic2 != (int)LINUX_REBOOT_MAGIC2C))
		return -EINVAL;

	switch (cmd)
	{
	case LINUX_REBOOT_CMD_CAD_ON:
		klog_smoke("REBOOT_CAD_ON");
		return 0;
	case LINUX_REBOOT_CMD_CAD_OFF:
		klog_smoke("REBOOT_CAD_OFF");
		return 0;
	case LINUX_REBOOT_CMD_RESTART:
		kernel_system_shutdown(IR0_SYSTEM_REBOOT);
		break;
	case LINUX_REBOOT_CMD_RESTART2:
		klog_smoke("REBOOT_RESTART2");
		kernel_system_shutdown(IR0_SYSTEM_REBOOT);
		break;
	case LINUX_REBOOT_CMD_HALT:
		kernel_system_shutdown(IR0_SYSTEM_HALT);
		break;
	case LINUX_REBOOT_CMD_POWER_OFF:
		kernel_system_shutdown(IR0_SYSTEM_POWEROFF);
		break;
	case LINUX_REBOOT_CMD_KEXEC:
		if (ir0_kexec_image_loaded())
		{
			ir0_kexec_execute();
			/* Magic payload returns here; soft reboot. */
			kernel_system_shutdown(IR0_SYSTEM_REBOOT);
		}
		klog_smoke("REBOOT_KEXEC_STUB");
		kernel_system_shutdown(IR0_SYSTEM_REBOOT);
		break;
	case LINUX_REBOOT_CMD_SW_SUSPEND:
		/*
		 * Linux fails this op with -EINVAL when hibernation support is
		 * absent; here the ACPI layer decides, so surface its result
		 * instead of claiming an unconditional suspend.
		 */
		ret = ir0_acpi_pm_try_suspend();
		if (ret < 0)
			return ret;
		return 0;
	default:
		return -EINVAL;
	}

	/* noreturn paths above */
	return 0;
}

int64_t sys_getpid(void)
{
  if (!process_get_current())
    return -ESRCH;
  /* The thread group id: every thread of a process reports the leader. */
  return pid_vnr(process_get_current()->tgid);
}

int64_t sys_gettid(void)
{
  pid_t tid;

  if (!process_get_current())
    return -ESRCH;

  tid = task_pid_vnr(process_get_current());

  return (int64_t)tid;
}

int64_t sys_getppid(void)
{
  if (!process_get_current())
    return -ESRCH;
  /* Linux: 0 for a parent outside the caller's pid namespace. */
  return (int64_t)pid_vnr(process_get_current()->ppid);
}

int64_t sys_getuid(void)
{
  if (!process_get_current())
    return -ESRCH;
  return (int64_t)process_get_current()->uid;
}

int64_t sys_geteuid(void)
{
  if (!process_get_current())
    return -ESRCH;
  return (int64_t)process_get_current()->euid;
}

int64_t sys_getgid(void)
{
  if (!process_get_current())
    return -ESRCH;
  return (int64_t)process_get_current()->gid;
}

int64_t sys_getegid(void)
{
  if (!process_get_current())
    return -ESRCH;
  return (int64_t)process_get_current()->egid;
}

int64_t sys_setuid(uid_t uid)
{
  ir0_cred_id_triplet_t ids;

  if (!process_get_current())
    return -ESRCH;

  process_cred_load_uid(process_get_current(), &ids);
  /* Privileged: real, effective and saved UID all become @uid (no way back). */
  if (capable(CAP_SETUID))
  {
    ids.real = (uint32_t)uid;
    ids.effective = (uint32_t)uid;
    ids.saved = (uint32_t)uid;
    process_cred_store_uid(process_get_current(), &ids);
    return 0;
  }

  /* Unprivileged: only the effective UID moves, and only to real or saved. */
  if ((uint32_t)uid == process_get_current()->uid || (uint32_t)uid == process_get_current()->suid)
  {
    ids.effective = (uint32_t)uid;
    process_cred_store_uid(process_get_current(), &ids);
    return 0;
  }

  return -EPERM;
}

int64_t sys_setgid(gid_t gid)
{
  if (!process_get_current())
    return -ESRCH;

  if (capable(CAP_SETGID))
  {
    process_get_current()->gid = (uint32_t)gid;
    process_get_current()->egid = (uint32_t)gid;
    process_get_current()->sgid = (uint32_t)gid;
    return 0;
  }

  if ((uint32_t)gid == process_get_current()->gid || (uint32_t)gid == process_get_current()->sgid)
  {
    process_get_current()->egid = (uint32_t)gid;
    return 0;
  }

  return -EPERM;
}

int64_t sys_umask(mode_t mask)
{
  if (!process_get_current())
    return -ESRCH;

  mode_t old = (mode_t)(process_get_current()->umask & 0777U);
  process_get_current()->umask = (uint32_t)(mask & 0777U);
  return (int64_t)old;
}

/* fork / vfork / clone / wait. */

int64_t sys_fork(void)
{
  int64_t r;
  if (!process_get_current())
    return -ESRCH;

  r = fork();
  return r > 0 ? pid_vnr((pid_t)r) : r;
}

/*
 * vfork(2) — Linux kernel_clone(CLONE_VFORK|CLONE_VM): parent remains blocked
 * until the child execs or _exits, and child writes are visible in the shared
 * mm. See kernel/fork.c wait_for_vfork_done / complete_vfork_done.
 */
int64_t sys_vfork(void)
{
	if (!process_get_current())
		return -ESRCH;
	pid_t r = vfork_process(NULL, CLONE_VFORK | CLONE_VM | SIGCHLD, NULL);

	return r > 0 ? pid_vnr(r) : r;
}

/*
 * clone_task — the task clone(2) and clone3(2) make, with the arguments in
 * the generic order (Linux kernel_clone()); @pidfile, if any, names it.
 * CLONE_VFORK|CLONE_VM: vfork semantics (no CLONE_THREAD).
 * CLONE_THREAD|CLONE_VM: lightweight thread sharing the caller's mm.
 * CLONE_SIGHAND: parent and child share one handler table.
 * Otherwise duplicates the address space like fork().
 * stack is the child user SP (clone(2) child stack); NULL keeps the
 * parent's stack (classic vfork).
 */
static int64_t clone_task(unsigned long flags, void *stack, int *parent_tid,
			  int *child_tid, unsigned long tls,
			  struct file *pidfile)
{
	int ret;

	/*
	 * Linux copy_process(): a thread shares the handlers (CLONE_THREAD
	 * needs CLONE_SIGHAND), and shared handlers need a shared address
	 * space (CLONE_SIGHAND needs CLONE_VM). Anything else is EINVAL.
	 */
	if ((flags & CLONE_THREAD) && !(flags & CLONE_SIGHAND))
		return -EINVAL;
	if ((flags & CLONE_SIGHAND) && !(flags & CLONE_VM))
		return -EINVAL;
	ret = clone_ns_flags_check(flags);
	if (ret != 0)
		return ret;

	if (flags & CLONE_VFORK)
	{
		if ((flags & CLONE_THREAD) || !(flags & CLONE_VM))
			return -EINVAL;
		ret = vfork_process(stack, flags, pidfile);
		return ret > 0 ? pid_vnr(ret) : ret;
	}

	if (flags & CLONE_THREAD)
	{
		ret = clone_thread(flags, stack, parent_tid, child_tid, tls);
		if (ret > 0 && pidfile)
		{
			/* It waits, as a fork child does, for this call's end. */
			process_t *child __free(put_task) =
				find_get_task_by_pid(ret);

			if (child)
				pidfd_bind(pidfile, child);
		}
		return ret > 0 ? pid_vnr(ret) : ret;
	}

	/* Linux copy_process(): an init has no parent to share. */
	if ((flags & CLONE_PARENT) &&
	    (process_pid(process_get_current()) == 1 ||
	     task_active_pid_ns(process_get_current())->child_reaper ==
		     process_get_current()->tgid))
		return -EINVAL;

	(void)tls;
	{
		pid_t pid = fork_with_stack(stack, flags);
		process_t *child = pid > 0 ? find_get_task_by_pid(pid) : NULL;
		int tid;

		/*
		 * The child stays blocked until this syscall returns, so the
		 * tid words are written before it can look at them. A copy may
		 * sleep on a fault while a SIGKILL ends the child: the reference
		 * keeps it.
		 */
		if (!child)
			return pid;
		if (pidfile)
			pidfd_bind(pidfile, child);
		/* Each side sees the number of its own pid namespace. */
		tid = (int)task_pid_vnr(child);
		if ((flags & CLONE_PARENT_SETTID) && parent_tid)
			(void)copy_to_user(parent_tid, &tid, sizeof(tid));
		tid = (int)task_pid_nr_ns(child, task_active_pid_ns(child));
		if ((flags & CLONE_CHILD_SETTID) && child_tid)
			(void)copy_to_user_mm(process_pgd(child),
					      (uintptr_t)child_tid, &tid,
					      sizeof(tid));
		if (flags & CLONE_CHILD_CLEARTID)
			child->set_tid_ptr = child_tid;
		/* CLONE_PARENT: the child is the caller's sibling. */
		if (flags & CLONE_PARENT)
		{
			child->ppid = process_get_current()->ppid;
			child->parent_tid =
				process_get_current()->parent_tid;
		}
		tid = (int)task_pid_vnr(child);
		put_task_struct(child);
		return tid;
	}
}

/*
 * Linux kernel_clone(): clone_task() and, for CLONE_PIDFD, a pidfd on the
 * child at *@upidfd, written before the child exists (Linux copy_process()
 * fails with EFAULT there). A thread's pidfd is a PIDFD_THREAD one.
 */
static int64_t kernel_clone(unsigned long flags, void *stack, int *parent_tid,
			    int *child_tid, unsigned long tls, int *upidfd)
{
	struct file *pidfile = NULL;
	int64_t ret;
	int pidfd = -1;

	if (flags & CLONE_PIDFD)
	{
		/* clone(2) returns both through one argument. */
		if ((flags & CLONE_PARENT_SETTID) && upidfd == parent_tid)
			return -EINVAL;
		pidfd = pidfd_prepare((flags & CLONE_THREAD) ? PIDFD_THREAD : 0,
				      &pidfile);
		if (pidfd < 0)
			return pidfd;
		if (copy_to_user(upidfd, &pidfd, sizeof(pidfd)) != 0)
		{
			put_unused_fd(pidfd);
			fput(pidfile);
			return -EFAULT;
		}
	}
	ret = clone_task(flags, stack, parent_tid, child_tid, tls, pidfile);
	if (!pidfile)
		return ret;
	if (ret < 0)
	{
		put_unused_fd(pidfd);
		fput(pidfile);
	}
	else
		fd_install(pidfd, pidfile);
	return ret;
}

/*
 * sys_clone — Linux __NR_clone, in this ISA's argument order. CLONE_PIDFD
 * puts the pidfd where @parent_tid points; CLONE_DETACHED, which clone(2)
 * otherwise ignores, cannot go with it.
 */
int64_t sys_clone(unsigned long flags, void *stack, int *parent_tid,
                  int *child_tid, unsigned long tls)
{
	if (!process_get_current())
		return -ESRCH;
	if ((flags & CLONE_PIDFD) && (flags & CLONE3_DETACHED))
		return -EINVAL;
	clone_abi_order(&child_tid, &tls);
	return kernel_clone(flags, stack, parent_tid, child_tid, tls,
			    parent_tid);
}

/*
 * Linux copy_struct_from_user() for struct clone_args: a smaller struct
 * leaves the newer fields 0, a larger one must have only zeros past ours.
 */
static int clone3_copy_args(struct clone_args *args, const void *uargs,
			    size_t usize)
{
	const unsigned char *tail = (const unsigned char *)uargs + sizeof(*args);
	unsigned char chunk[64];
	size_t left;
	size_t n;
	size_t i;

	if (usize > IR0_MM_PAGE_SIZE)
		return -E2BIG;
	if (usize < CLONE_ARGS_SIZE_VER0)
		return -EINVAL;
	memset(args, 0, sizeof(*args));
	if (copy_from_user(args, uargs,
			   usize < sizeof(*args) ? usize : sizeof(*args)) != 0)
		return -EFAULT;
	left = usize > sizeof(*args) ? usize - sizeof(*args) : 0;
	for (; left; left -= n, tail += n)
	{
		n = left < sizeof(chunk) ? left : sizeof(chunk);
		if (copy_from_user(chunk, tail, n) != 0)
			return -EFAULT;
		for (i = 0; i < n; i++)
			if (chunk[i])
				return -E2BIG;
	}
	return 0;
}

/*
 * The checks of Linux copy_clone_args_from_user() and clone3_args_valid():
 * known flags only, none of the CSIGNAL bits or CLONE_DETACHED, a valid
 * exit_signal (and none for a thread or CLONE_PARENT), and a stack given
 * with its size or not at all.
 */
static int clone3_args_check(const struct clone_args *args, size_t usize)
{
	if (args->set_tid_size > CLONE3_MAX_SET_TID ||
	    (!args->set_tid && args->set_tid_size) ||
	    (args->set_tid && !args->set_tid_size))
		return -EINVAL;
	if ((args->exit_signal & ~(uint64_t)CSIGNAL) ||
	    args->exit_signal > _NSIG)
		return -EINVAL;
	if ((args->flags & CLONE_INTO_CGROUP) &&
	    (args->cgroup > INT32_MAX || usize < CLONE_ARGS_SIZE_VER2))
		return -EINVAL;
	if (args->flags & ~(CLONE3_LEGACY_FLAGS | CLONE_CLEAR_SIGHAND |
			    CLONE_INTO_CGROUP))
		return -EINVAL;
	if (args->flags & (CLONE3_DETACHED | (CSIGNAL & ~CLONE3_NEWTIME)))
		return -EINVAL;
	if ((args->flags & CLONE_SIGHAND) &&
	    (args->flags & CLONE_CLEAR_SIGHAND))
		return -EINVAL;
	if ((args->flags & (CLONE_THREAD | CLONE_PARENT)) && args->exit_signal)
		return -EINVAL;
	if (args->stack ? !args->stack_size : args->stack_size != 0)
		return -EINVAL;
	if (args->stack && !access_ok((const void *)(uintptr_t)args->stack,
				      args->stack_size))
		return -EINVAL;
	return 0;
}

/*
 * sys_clone3 — Linux clone3(2): clone(2) with its arguments in a struct
 * clone_args of @size bytes. The stack is given by its base and size, and
 * CLONE_CLEAR_SIGHAND starts the child with default handlers.
 *
 * CLONE_PIDFD puts a pidfd on the child at @pidfd.
 *
 * CLONE_INTO_CGROUP births the child in the cgroup @cgroup names (Linux
 * cgroup_css_set_fork()). Choosing the pid (set_tid) for a caller with
 * CAP_SYS_ADMIN is EINVAL; without it that is EPERM, as on Linux.
 */
int64_t sys_clone3(void *uargs, size_t size)
{
	struct clone_args args;
	void *stack = NULL;
	int64_t cloned;
	int ret;

	if (!process_get_current())
		return -ESRCH;
	ret = clone3_copy_args(&args, uargs, size);
	if (ret == 0)
		ret = clone3_args_check(&args, size);
	if (ret != 0)
		return ret;
	if (args.set_tid_size)
		return capable(CAP_SYS_ADMIN) ? -EINVAL : -EPERM;
	if (args.flags & CLONE_INTO_CGROUP)
	{
		ret = cgroup_clone_into_begin((int)args.cgroup);
		if (ret)
			return ret;
	}
	/* The stack grows down on every ISA IR0 runs on. */
	if (args.stack)
		stack = (void *)(uintptr_t)(args.stack + args.stack_size);
	cloned = kernel_clone((unsigned long)(args.flags | args.exit_signal),
			      stack, (int *)(uintptr_t)args.parent_tid,
			      (int *)(uintptr_t)args.child_tid,
			      (unsigned long)args.tls,
			      (int *)(uintptr_t)args.pidfd);
	if (args.flags & CLONE_INTO_CGROUP)
		cgroup_clone_into_end();
	return cloned;
}


/* Body of sys_wait4 once pid and options are already the wait4 ABI. */
static int64_t wait4_reap(pid_t pid, int *status, int options,
			  struct wait_child *child)
{
  /* -INT_MIN is not a process group (kernel_wait4()). */
  if (pid == INT32_MIN)
    return -ESRCH;
  /* A child or a group by the caller's number: none it cannot see. */
  if (pid > 0 && !(pid = pid_from_vnr(pid)))
    return -ECHILD;
  if (pid < -1 && !(pid = -pid_from_vnr(-pid)))
    return -ECHILD;
  if (process_get_current()->mode == USER_MODE)
    process_wait_options_set(process_get_current(), options);

  if (IR0_DEBUG_WAIT)
  {
    klog_debug_fmt("WAIT", "[WAIT4_WNOHANG_AUDIT] wait_begin parent=%x target=%x options=%x wait_target_pid=%x wait_options=%x", (unsigned)((uint32_t)process_get_current()->task.pid), (unsigned)((uint32_t)pid), (unsigned)((uint32_t)options), (unsigned)((uint32_t)process_wait_target_pid(process_get_current())), (unsigned)((uint32_t)process_wait_options(process_get_current())));
    klog_debug_fmt("WAIT", "[WAIT_EXIT_AUDIT][sys_wait4] entry parent_pid=%x wait_pid=%x status_ptr=%llx options=%llx", (unsigned)((uint32_t)process_get_current()->task.pid), (unsigned)((uint32_t)pid), (unsigned long long)((uint64_t)(uintptr_t)status), (unsigned long long)((uint64_t)(unsigned int)options));
  }

  {
    int64_t ret = process_wait(pid, status, options, child);

    if (IR0_DEBUG_WAIT)
    {
      klog_debug_fmt("WAIT", "[WAIT4_WNOHANG_AUDIT] wait_return parent=%x ret=%llx status_write=%s", (unsigned)((uint32_t)process_get_current()->task.pid), (unsigned long long)((uint64_t)ret), ret > 0 ? "yes" : "no");
      klog_debug_fmt("WAIT", "[WAIT_EXIT_AUDIT][sys_wait4] return parent_pid=%x ret=%llx", (unsigned)((uint32_t)process_get_current()->task.pid), (unsigned long long)((uint64_t)ret));
    }
    return ret;
  }
}

/* The @ru of wait4(2) and waitid(2): what the child used. 0 or -EFAULT. */
static int wait_put_rusage(void *ru, const struct task_usage *usage)
{
  struct rusage kr;

  if (!ru)
    return 0;
  task_usage_to_rusage(usage, &kr);
  return copy_to_user(ru, &kr, sizeof(kr)) != 0 ? -EFAULT : 0;
}

int64_t sys_wait4(pid_t pid, int *status, int options, void *rusage)
{
  struct wait_child child;
  int64_t ret;
  int word = 0;

  if (!process_get_current())
    return -ESRCH;

  if (process_get_current()->mode == USER_MODE)
  {
    /* Read the wait arguments from the syscall frame (pt_regs). */
    pid = (pid_t)process_syscall_arg(process_get_current(), 0);
    options = (int)process_syscall_arg(process_get_current(), 2);
  }

  /* Linux kernel_wait4(): unknown option bits fail before any lookup. */
  if ((unsigned int)options & ~(unsigned int)WAIT4_VALID_OPTIONS)
    return -EINVAL;
  ret = wait4_reap(pid, &word, options, &child);
  if (ret <= 0)
    return ret;
  /* The child is reaped first: a bad pointer is then EFAULT. */
  if (status && process_get_current()->mode == KERNEL_MODE)
    *status = word;
  else if (status && copy_to_user(status, &word, sizeof(word)) != 0)
    return -EFAULT;
  return wait_put_rusage(rusage, &child.usage) != 0 ? -EFAULT : ret;
}

/*
 * Linux pidfd_get_pid() for waitid(P_PIDFD): the number of the task @fd
 * names in the caller's pid namespace (ECHILD when it has none there or
 * was reaped: no child matches), and whether the pidfd is nonblocking.
 */
static int64_t waitid_pidfd(int fd, pid_t *wait_pid, int *nonblock)
{
	struct file *f __free(fput) = fget(fd);
	process_t *t = pidfd_task(f, NULL);

	if (!t)
		return -EBADF;
	*nonblock = file_nonblock(f);
	*wait_pid = t->lifecycle == PROCESS_LIFECYCLE_DEAD ? 0 : task_pid_vnr(t);
	return *wait_pid ? 0 : -ECHILD;
}

/*
 * sys_waitid — Linux waitid(2): the next exit (WEXITED), stop (WSTOPPED) or
 * continue (WCONTINUED) of a matching child, whichever the options ask for;
 * WNOWAIT leaves it to be reported again. Success is 0, and the siginfo says
 * which child and what happened; with WNOHANG and no news it is all zeros.
 */
int64_t sys_waitid(int idtype, pid_t id, siginfo_t *infop, int options,
		   void *ru)
{
	pid_t wait_pid;
	int wait_opts;
	int raw = 0;
	int child_pid;
	int child_status;
	int64_t ret;
	siginfo_t info;
	struct wait_child child;
	int nonblock = 0;

	if (!process_get_current())
		return -ESRCH;

	if (process_get_current()->mode == USER_MODE)
	{
		idtype = (int)process_syscall_arg(process_get_current(), 0);
		id = (pid_t)process_syscall_arg(process_get_current(), 1);
		infop = (siginfo_t *)(uintptr_t)process_syscall_arg(
			process_get_current(), 2);
		options = (int)process_syscall_arg(process_get_current(), 3);
	}

	if ((unsigned int)options & ~(unsigned int)WAITID_VALID_OPTIONS)
		return -EINVAL;
	if (!(options & (WEXITED | WSTOPPED | WCONTINUED)))
		return -EINVAL;

	switch (idtype)
	{
	case P_ALL:
		wait_pid = (pid_t)-1;
		break;
	case P_PID:
		if (id <= 0)
			return -EINVAL;
		wait_pid = id;
		break;
	case P_PIDFD:
		if (id < 0)
			return -EINVAL;
		ret = waitid_pidfd(id, &wait_pid, &nonblock);
		if (ret != 0)
			return ret;
		break;
	case P_PGID:
		/*
		 * process_wait already matches pid 0 to the caller's group
		 * and pid < -1 to that process group (setpgid stores pgid).
		 */
		if (id < 0)
			return -EINVAL;
		wait_pid = (id == 0) ? (pid_t)0 : (pid_t)(-id);
		break;
	default:
		return -EINVAL;
	}

	wait_opts = options & ~WEXITED;
	if (!(options & WEXITED))
		wait_opts |= __WNOEXIT;
	/* A nonblocking pidfd waits as WNOHANG, but says EAGAIN for nothing. */
	if (nonblock)
		wait_opts |= WNOHANG;
	ret = wait4_reap(wait_pid, &raw, wait_opts, &child);
	if (ret == 0 && nonblock && !(options & WNOHANG))
		return -EAGAIN;
	if (ret > 0 && wait_put_rusage(ru, &child.usage) != 0)
		return -EFAULT;
	if (ret < 0 || !infop)
		return ret < 0 ? ret : 0;

	memset(&info, 0, sizeof(info));
	child_pid = (int)ret;
	/* WNOHANG and nothing to tell: si_signo and si_pid are 0. */
	info.si_signo = ret > 0 ? SIGCHLD : 0;
	if (raw == WSTATUS_CONTINUED)
	{
		info.si_code = CLD_CONTINUED;
		child_status = SIGCONT;
	}
	else if ((raw & 0xff) == 0x7f)
	{
		info.si_code = CLD_STOPPED;
		child_status = (raw >> 8) & 0xff;
	}
	else if (WIFEXITED(raw))
	{
		info.si_code = ret > 0 ? CLD_EXITED : 0;
		child_status = WEXITSTATUS(raw);
	}
	else
	{
		info.si_code = (raw & 0x80) ? CLD_DUMPED : CLD_KILLED;
		child_status = raw & 0x7f;
	}
	/* Linux wait_task_zombie() and friends: the child and its real uid. */
	info._sifields._sigchld.si_pid = child_pid;
	info._sifields._sigchld.si_status = child_status;
	if (ret > 0)
		info._sifields._sigchld.si_uid = child.uid;

	if (process_get_current()->mode == KERNEL_MODE)
	{
		*infop = info;
		return 0;
	}
	if (copy_to_user(infop, &info, sizeof(info)) != 0)
		return -EFAULT;
	return 0;
}

/*
 * sys_prctl — Linux prctl(2): pdeathsig, dumpable, name, timer slack,
 * child subreaper and no_new_privs; cap_task_prctl() serves the
 * capability options.
 * PR_SET_NO_NEW_PRIVS is one-way: once set it cannot be cleared, and it makes
 * every later execve ignore set-user-ID / set-group-ID bits.
 */
/* prctl, set_tid_address, rlimit, getrandom. */

int64_t sys_prctl(int option, unsigned long arg2, unsigned long arg3,
                  unsigned long arg4, unsigned long arg5)
{
  if (!process_get_current())
    return -ESRCH;

  switch (option)
  {
  case PR_SET_PDEATHSIG:
    if (arg2 > _NSIG)
      return -EINVAL;
    process_get_current()->pdeathsig = (int)arg2;
    return 0;
  case PR_GET_PDEATHSIG:
    {
      int word = process_get_current()->pdeathsig;

      if (copy_to_user((void *)(uintptr_t)arg2, &word, sizeof(word)) != 0)
        return -EFAULT;
    }
    return 0;
  case PR_SET_DUMPABLE:
    if (arg2 > 1)
      return -EINVAL;
    process_get_current()->dumpable = (uint8_t)arg2;
    return 0;
  case PR_GET_DUMPABLE:
    return (int64_t)process_get_current()->dumpable;
  case PR_SET_NAME:
    {
      char comm[sizeof(process_get_current()->comm)];
      long n;

      memset(comm, 0, sizeof(comm));
      n = strncpy_from_user(comm, (const char *)(uintptr_t)arg2,
                            (long)sizeof(comm));
      if (n < 0)
        return n;
      comm[sizeof(comm) - 1] = '\0';
      memcpy(process_get_current()->comm, comm, sizeof(comm));
    }
    return 0;
  case PR_GET_NAME:
    if (copy_to_user((void *)(uintptr_t)arg2, process_get_current()->comm,
                     sizeof(process_get_current()->comm)) != 0)
      return -EFAULT;
    return 0;
  case PR_SET_TIMERSLACK:
    /* Linux kernel/sys.c: 0 restores the default the task was forked with. */
    process_get_current()->timer_slack_ns =
        arg2 ? (uint64_t)arg2 : process_get_current()->default_timer_slack_ns;
    return 0;
  case PR_GET_TIMERSLACK:
    return (int64_t)process_get_current()->timer_slack_ns;
  case PR_SET_CHILD_SUBREAPER:
    process_get_current()->is_child_subreaper = arg2 ? 1 : 0;
    return 0;
  case PR_GET_CHILD_SUBREAPER:
    {
      int word = process_get_current()->is_child_subreaper;

      if (copy_to_user((void *)(uintptr_t)arg2, &word, sizeof(word)) != 0)
        return -EFAULT;
    }
    return 0;
  case PR_SET_NO_NEW_PRIVS:
    if (arg2 != 1 || arg3 || arg4 || arg5)
      return -EINVAL;
    process_get_current()->no_new_privs = 1;
    return 0;
  case PR_GET_NO_NEW_PRIVS:
    if (arg2 || arg3 || arg4 || arg5)
      return -EINVAL;
    return (int64_t)process_get_current()->no_new_privs;
  default:
    {
      int64_t ret = cap_task_prctl(option, arg2, arg3, arg4, arg5);

      return ret == -ENOSYS ? -EINVAL : ret;
    }
  }
}

int64_t sys_arch_prctl(int code, unsigned long addr)
{
  uint64_t fsbase;

  if (!process_get_current())
    return -ESRCH;

  if (code == ARCH_SET_FS)
  {
    /*
     * Linux do_arch_prctl_64: ARCH_SET_FS rejects addr >= TASK_SIZE
     * (-EPERM). 0 clears the base. A failed mmap/brk (-EROFS == -30)
     * used as the TLS pointer installed FS=0xffffffffffffffe2; the next
     * TCB store then #PF'd the session shell at that address.
     */
    if (addr != 0 &&
        (addr < mm_user_va_start() || addr >= mm_user_va_end()))
      return -EPERM;
    process_tls_set(process_get_current(), (uint64_t)addr);
    set_tls((uint64_t)addr);
    return 0;
  }

  if (code == ARCH_GET_FS)
  {
    if (addr == 0)
      return -EINVAL;
    fsbase = process_tls_get(process_get_current());
    if (copy_to_user((void *)(uintptr_t)addr, &fsbase, sizeof(uint64_t)) != 0)
      return -EFAULT;
    return 0;
  }

  return tls_arch_prctl(&process_get_current()->task, code, addr);
}

/*
 * sys_set_tid_address - Linux set_tid_address(2).
 */
int64_t sys_set_tid_address(int *tidptr)
{
  if (!process_get_current())
    return -ESRCH;

  if (tidptr && !access_ok(tidptr, sizeof(int)))
    return -EFAULT;

  process_get_current()->set_tid_ptr = tidptr;
  return (int64_t)process_get_current()->task.pid;
}

int64_t sys_prlimit64(pid_t pid, unsigned int resource, const void *new_limit,
                      void *old_limit)
{
  process_t *target = process_get_current();
  uint64_t lim[2];

  if (!process_get_current())
    return -ESRCH;

  if (pid != 0 && pid != (pid_t)process_get_current()->task.pid)
    return -ESRCH;

  if (resource >= IR0_RLIM_NLIMITS)
    return -EINVAL;

  if (old_limit)
  {
    lim[0] = target->rlimits[resource].rlim_cur;
    lim[1] = target->rlimits[resource].rlim_max;
    if (copy_to_user(old_limit, lim, 16) != 0)
      return -EFAULT;
  }

  if (new_limit)
  {
    if (copy_from_user(lim, new_limit, 16) != 0)
      return -EFAULT;
    if (lim[0] > lim[1])
      return -EINVAL;
    /* Same ceiling as Linux sysctl_nr_open: nobody may exceed it. */
    if (resource == IR0_RLIMIT_NOFILE &&
	lim[1] > (uint64_t)IR0_NOFILE_CEILING)
      return -EPERM;
    if (lim[1] > target->rlimits[resource].rlim_max &&
	!capable(CAP_SYS_RESOURCE))
      return -EPERM;
    target->rlimits[resource].rlim_cur = lim[0];
    target->rlimits[resource].rlim_max = lim[1];
  }

  return 0;
}

int64_t sys_getrlimit(unsigned int resource, void *rlim)
{
  return sys_prlimit64(0, resource, NULL, rlim);
}
