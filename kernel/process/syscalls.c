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
#include <ir0/compat.h>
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
#include <ir0/user_namespace.h>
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
#define PR_GET_SECCOMP 21
#define PR_SET_SECCOMP 22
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
		gid_t g = from_kgid_munged(current_user_ns(),
					   process_get_current()->groups[i]);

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
	if (!ns_capable(current_user_ns(), CAP_SETGID) ||
	    !userns_may_setgroups(current_user_ns()))
		return -EPERM;
	if (size > IR0_NGROUPS_MAX)
		return -EINVAL;
	/* Copy the whole list first: a fault part-way must change nothing. */
	if (size > 0 && copy_from_user(groups, list, size * sizeof(gid_t)) != 0)
		return -EFAULT;
	/* Linux groups_from_user(): each is a group of the namespace. */
	for (i = 0; i < size; i++)
	{
		groups[i] = make_kgid(current_user_ns(), groups[i]);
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

	if (current_make_kuid(&ruid) != 0 ||
	    current_make_kuid(&euid) != 0)
		return -EINVAL;
	process_cred_load_uid(process_get_current(), &ids);
	ret = ir0_cred_setreid(&ids, (uint32_t)ruid, (uint32_t)euid,

			       ns_capable(current_user_ns(), CAP_SETUID));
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

	if (current_make_kgid(&rgid) != 0 ||
	    current_make_kgid(&egid) != 0)
		return -EINVAL;
	process_cred_load_gid(process_get_current(), &ids);
	ret = ir0_cred_setreid(&ids, (uint32_t)rgid, (uint32_t)egid,

			       ns_capable(current_user_ns(), CAP_SETGID));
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

	if (current_make_kuid(&ruid) != 0 ||
	    current_make_kuid(&euid) != 0 ||
	    current_make_kuid(&suid) != 0)
		return -EINVAL;
	process_cred_load_uid(process_get_current(), &ids);
	ret = ir0_cred_setresid(&ids, (uint32_t)ruid, (uint32_t)euid,
				(uint32_t)suid,
			       ns_capable(current_user_ns(), CAP_SETUID));
	if (ret < 0)
		return ret;
	process_cred_store_uid(process_get_current(), &ids);
	return 0;
}

int64_t sys_getresuid(uid_t *ruid, uid_t *euid, uid_t *suid)
{
	const struct user_namespace *ns = current_user_ns();
	uid_t u;
	uid_t eu;
	uid_t su;
	int ret;

	if (!process_get_current())
		return -ESRCH;

	u = from_kuid_munged(ns, process_get_current()->uid);
	eu = from_kuid_munged(ns, process_get_current()->euid);
	su = from_kuid_munged(ns, process_get_current()->suid);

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

	if (current_make_kgid(&rgid) != 0 ||
	    current_make_kgid(&egid) != 0 ||
	    current_make_kgid(&sgid) != 0)
		return -EINVAL;
	process_cred_load_gid(process_get_current(), &ids);
	ret = ir0_cred_setresid(&ids, (uint32_t)rgid, (uint32_t)egid,
				(uint32_t)sgid,
			       ns_capable(current_user_ns(), CAP_SETGID));
	if (ret < 0)
		return ret;
	process_cred_store_gid(process_get_current(), &ids);
	return 0;
}

int64_t sys_getresgid(gid_t *rgid, gid_t *egid, gid_t *sgid)
{
	const struct user_namespace *ns = current_user_ns();
	gid_t g;
	gid_t eg;
	gid_t sg;
	int ret;

	if (!process_get_current())
		return -ESRCH;

	g = from_kgid_munged(ns, process_get_current()->gid);
	eg = from_kgid_munged(ns, process_get_current()->egid);
	sg = from_kgid_munged(ns, process_get_current()->sgid);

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
  return (int64_t)from_kuid_munged(current_user_ns(),
                                   process_get_current()->uid);
}

int64_t sys_geteuid(void)
{
  if (!process_get_current())
    return -ESRCH;
  return (int64_t)from_kuid_munged(current_user_ns(),
                                   process_get_current()->euid);
}

int64_t sys_getgid(void)
{
  if (!process_get_current())
    return -ESRCH;
  return (int64_t)from_kgid_munged(current_user_ns(),
                                   process_get_current()->gid);
}

int64_t sys_getegid(void)
{
  if (!process_get_current())
    return -ESRCH;
  return (int64_t)from_kgid_munged(current_user_ns(),
                                   process_get_current()->egid);
}

int64_t sys_setuid(uid_t uid)
{
  ir0_cred_id_triplet_t ids;

  if (!process_get_current())
    return -ESRCH;

  uid = make_kuid(current_user_ns(), uid);
  if (uid == (uid_t)-1)
    return -EINVAL;
  process_cred_load_uid(process_get_current(), &ids);
  /* Privileged: real, effective and saved UID all become @uid (no way back). */
  if (ns_capable(current_user_ns(), CAP_SETUID))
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

  gid = make_kgid(current_user_ns(), gid);
  if (gid == (gid_t)-1)
    return -EINVAL;
  if (ns_capable(current_user_ns(), CAP_SETGID))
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
	if (size > IR0_MM_PAGE_SIZE)
		return -E2BIG;
	if (size < CLONE_ARGS_SIZE_VER0)
		return -EINVAL;
	ret = copy_struct_from_user(&args, sizeof(args), uargs, size);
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
  return copy_longs_to_user(ru, &kr, sizeof(kr) / sizeof(long)) != 0 ? -EFAULT : 0;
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
		info._sifields._sigchld.si_uid =
			from_kuid_munged(current_user_ns(), child.uid);

	if (process_get_current()->mode == KERNEL_MODE)
	{
		*infop = info;
		return 0;
	}
	return copy_siginfo_to_user(infop, &info);
}

/*
 * sys_prctl — Linux prctl(2): pdeathsig, dumpable, name, timer slack,
 * child subreaper, seccomp and no_new_privs; cap_task_prctl() serves the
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

      n = strncpy_from_user(comm, (const char *)(uintptr_t)arg2,
                            (long)sizeof(comm));
      if (n < 0)
        return n;
      comm[sizeof(comm) - 1] = '\0';
      set_task_comm(process_get_current(), comm);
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
  case PR_GET_SECCOMP:
    return prctl_get_seccomp();
  case PR_SET_SECCOMP:
    return prctl_set_seccomp(arg2, (void *)(uintptr_t)arg3);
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

/*
 * Linux check_prlimit_permission(): the caller's own process, one whose three
 * user and group ids are the caller's real ones, or any with
 * CAP_SYS_RESOURCE.
 */
static bool prlimit_allowed(const process_t *p)
{
	const process_t *self = process_get_current();

	return p->tgid == self->tgid ||
	       (self->uid == p->euid && self->uid == p->suid &&
		self->uid == p->uid && self->gid == p->egid &&
		self->gid == p->sgid && self->gid == p->gid) ||
	       ns_capable(p->user_ns, CAP_SYS_RESOURCE);
}

/*
 * The limits are of the process: each thread has a copy and they change
 * together, under the registry lock, which the caller holds (Linux
 * signal->rlim).
 */
void process_set_rlimit(process_t *p, unsigned int resource, uint64_t cur,
			uint64_t max)
{
	process_t *t;

	for (t = process_list; t; t = t->next)
	{
		if (t->tgid != p->tgid)
			continue;
		t->rlimits[resource].rlim_cur = cur;
		t->rlimits[resource].rlim_max = max;
	}
}

/*
 * Linux do_prlimit(): the soft and the hard limit. @lim and @old can be NULL.
 */
int64_t do_prlimit(pid_t pid, unsigned int resource, const uint64_t lim[2],
		   uint64_t old[2])
{
	uint64_t was[2];
	uint64_t flags;
	process_t *p __free(put_task) = NULL;

	if (!process_get_current())
		return -ESRCH;
	p = pid ? find_get_task_by_vpid(pid)
		: find_get_task_by_pid(process_get_current()->task.pid);
	if (!p)
		return -ESRCH;
	if (!prlimit_allowed(p))
		return -EPERM;
	if (resource >= IR0_RLIM_NLIMITS)
		return -EINVAL;
	if (lim)
	{
		if (lim[0] > lim[1])
			return -EINVAL;
		if (resource == IR0_RLIMIT_NOFILE && lim[1] > sysctl_nr_open)
			return -EPERM;
	}

	flags = process_registry_lock();
	was[0] = p->rlimits[resource].rlim_cur;
	was[1] = p->rlimits[resource].rlim_max;
	if (lim && lim[1] > was[1] && !capable(CAP_SYS_RESOURCE))
	{
		process_registry_unlock(flags);
		return -EPERM;
	}
	if (lim)
		process_set_rlimit(p, resource, lim[0], lim[1]);
	process_registry_unlock(flags);
	if (old)
		memcpy(old, was, sizeof(was));
	return 0;
}

int64_t sys_prlimit64(pid_t pid, unsigned int resource, const void *new_limit,
		      void *old_limit)
{
	uint64_t lim[2];
	uint64_t old[2];
	int64_t ret;

	if (new_limit && copy_from_user(lim, new_limit, sizeof(lim)) != 0)
		return -EFAULT;
	ret = do_prlimit(pid, resource, new_limit ? lim : NULL, old);
	if (ret == 0 && old_limit &&
	    copy_to_user(old_limit, old, sizeof(old)) != 0)
		return -EFAULT;
	return ret;
}

int64_t sys_setrlimit(unsigned int resource, const void *rlim)
{
	return rlim ? sys_prlimit64(0, resource, rlim, NULL) : -EFAULT;
}

int64_t sys_getrlimit(unsigned int resource, void *rlim)
{
  return sys_prlimit64(0, resource, NULL, rlim);
}
