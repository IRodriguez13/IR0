/* SPDX-License-Identifier: GPL-3.0-only */
/**
 * IR0 Kernel — Core system software
 * Copyright (C) 2026  Iván Rodriguez
 *
 * This file is part of the IR0 Operating System.
 * Distributed under the terms of the GNU General Public License v3.0.
 * See the LICENSE file in the project root for full license information.
 *
 * File: capability.c
 * Description: POSIX capability sets of a task: capget(2), capset(2) and
 *              their exec and setuid transformations (Linux
 *              kernel/capability.c, security/commoncap.c). IR0 has no file
 *              capabilities and no user namespaces.
 */

#include "process_syscalls.h"
#include <ir0/capability.h>
#include <ir0/copy_user.h>
#include <ir0/cred.h>
#include <ir0/ptrace.h>
#include <linux/prctl.h>
#include <linux/securebits.h>
#include <string.h>

static bool issecure(const process_t *p, int bit)
{
	return (p->securebits & issecure_mask(bit)) != 0;
}

bool capable(int cap)
{
	const process_t *p = process_get_current();

	if (!cap_valid(cap))
		return false;
	/* Boot code before the first task runs with every capability. */
	return !p || (p->cap_effective & (1ULL << cap)) != 0;
}

bool cap_safe_nice(const process_t *p)
{
	const process_t *self = process_get_current();

	/* Boot code before the first task runs with every capability. */
	if (!self)
		return true;
	return !(p->cap_permitted & ~self->cap_permitted) ||
	       capable(CAP_SYS_NICE);
}

void cap_init_full(process_t *p)
{
	p->cap_inheritable = 0;
	p->cap_permitted = CAP_VALID_MASK;
	p->cap_effective = CAP_VALID_MASK;
	p->cap_bset = CAP_VALID_MASK;
	p->cap_ambient = 0;
	p->securebits = 0;
}

void cap_task_fix_setuid(process_t *p, uint32_t old_uid, uint32_t old_euid,
			 uint32_t old_suid)
{
	if (issecure(p, SECURE_NO_SETUID_FIXUP))
		return;
	/* Leaving uid 0 in all three ids drops the root privileges. */
	if ((old_uid == ROOT_UID || old_euid == ROOT_UID ||
	     old_suid == ROOT_UID) &&
	    p->uid != ROOT_UID && p->euid != ROOT_UID && p->suid != ROOT_UID)
	{
		if (!issecure(p, SECURE_KEEP_CAPS))
		{
			p->cap_permitted = 0;
			p->cap_effective = 0;
		}
		p->cap_ambient = 0;
	}
	if (old_euid == ROOT_UID && p->euid != ROOT_UID)
		p->cap_effective = 0;
	if (old_euid != ROOT_UID && p->euid == ROOT_UID)
		p->cap_effective = p->cap_permitted;
}

void cap_bprm_creds_from_file(process_t *p, uint32_t old_euid,
			      uint32_t old_egid)
{
	bool effective = false;
	bool id_changed = p->euid != old_euid || p->egid != old_egid;
	uint64_t permitted = 0;

	/* Root execs as if the file had every capability (SECURE_NOROOT off). */
	if (!issecure(p, SECURE_NOROOT) &&
	    (p->euid == ROOT_UID || p->uid == ROOT_UID))
	{
		permitted = p->cap_bset | p->cap_inheritable;
		effective = p->euid == ROOT_UID;
	}
	/*
	 * Whoever traces the task without CAP_SYS_PTRACE would gain what the
	 * image grants. Without CAP_SETUID the set-id bits do not apply, and
	 * the image grants no capability the task did not have.
	 */
	if ((id_changed || (permitted & ~p->cap_permitted)) &&
	    (p->no_new_privs || !ptracer_capable(p)))
	{
		if (p->no_new_privs || !(p->cap_effective & (1ULL << CAP_SETUID)))
		{
			p->euid = p->uid;
			p->egid = p->gid;
		}
		permitted &= p->cap_permitted;
	}
	/* POSIX: the saved ids track the effective ids of the new image. */
	p->suid = p->euid;
	p->sgid = p->egid;
	/* A set-id image drops the ambient set. */
	if (id_changed)
		p->cap_ambient = 0;
	p->cap_permitted = (permitted | p->cap_ambient) & CAP_VALID_MASK;
	p->cap_effective = effective ? p->cap_permitted : p->cap_ambient;
	p->securebits &= ~issecure_mask(SECURE_KEEP_CAPS);
}

/* The number of __user_cap_data_struct the header's version uses. */
static int cap_validate_magic(cap_user_header_t header, unsigned int *tocopy)
{
	uint32_t version;
	uint32_t preferred = _LINUX_CAPABILITY_VERSION_3;

	if (copy_from_user(&version, &header->version, sizeof(version)) != 0)
		return -EFAULT;
	switch (version)
	{
	case _LINUX_CAPABILITY_VERSION_1:
		*tocopy = _LINUX_CAPABILITY_U32S_1;
		return 0;
	case _LINUX_CAPABILITY_VERSION_2:
	case _LINUX_CAPABILITY_VERSION_3:
		*tocopy = _LINUX_CAPABILITY_U32S_3;
		return 0;
	default:
		if (copy_to_user(&header->version, &preferred,
				 sizeof(preferred)) != 0)
			return -EFAULT;
		return -EINVAL;
	}
}

int64_t sys_capget(cap_user_header_t header, cap_user_data_t dataptr)
{
	struct __user_cap_data_struct kdata[2];
	unsigned int tocopy = 0;
	process_t *target;
	pid_t pid;
	int ret;

	ret = cap_validate_magic(header, &tocopy);
	/* A NULL data pointer only probes the version. */
	if (!dataptr || ret != 0)
		return (!dataptr && ret == -EINVAL) ? 0 : ret;
	if (copy_from_user(&pid, &header->pid, sizeof(pid)) != 0)
		return -EFAULT;
	if (pid < 0)
		return -EINVAL;
	if (pid == 0)
		pid = process_get_current()->task.pid;
	target = find_get_task_by_vpid(pid);
	if (!target)
		return -ESRCH;
	kdata[0].effective = (uint32_t)target->cap_effective;
	kdata[1].effective = (uint32_t)(target->cap_effective >> 32);
	kdata[0].permitted = (uint32_t)target->cap_permitted;
	kdata[1].permitted = (uint32_t)(target->cap_permitted >> 32);
	kdata[0].inheritable = (uint32_t)target->cap_inheritable;
	kdata[1].inheritable = (uint32_t)(target->cap_inheritable >> 32);
	put_task_struct(target);
	if (copy_to_user(dataptr, kdata, tocopy * sizeof(kdata[0])) != 0)
		return -EFAULT;
	return 0;
}

static uint64_t mk_kernel_cap(uint32_t low, uint32_t high)
{
	return ((uint64_t)low | ((uint64_t)high << 32)) & CAP_VALID_MASK;
}

/* Linux cap_capset(): what the new sets may hold. */
int64_t sys_capset(cap_user_header_t header, const cap_user_data_t data)
{
	struct __user_cap_data_struct kdata[2];
	process_t *p = process_get_current();
	uint64_t effective;
	uint64_t permitted;
	uint64_t inheritable;
	unsigned int tocopy = 0;
	pid_t pid;
	int ret;

	ret = cap_validate_magic(header, &tocopy);
	if (ret != 0)
		return ret;
	if (copy_from_user(&pid, &header->pid, sizeof(pid)) != 0)
		return -EFAULT;
	if (pid != 0 && pid != p->task.pid)
		return -EPERM;
	memset(kdata, 0, sizeof(kdata));
	if (copy_from_user(kdata, data, tocopy * sizeof(kdata[0])) != 0)
		return -EFAULT;
	effective = mk_kernel_cap(kdata[0].effective, kdata[1].effective);
	permitted = mk_kernel_cap(kdata[0].permitted, kdata[1].permitted);
	inheritable = mk_kernel_cap(kdata[0].inheritable, kdata[1].inheritable);

	/* No new inheritable bits without CAP_SETPCAP or outside the bset. */
	if (!capable(CAP_SETPCAP) &&
	    (inheritable & ~(p->cap_inheritable | p->cap_permitted)))
		return -EPERM;
	if (inheritable & ~(p->cap_inheritable | p->cap_bset))
		return -EPERM;
	if (permitted & ~p->cap_permitted)
		return -EPERM;
	if (effective & ~permitted)
		return -EPERM;

	p->cap_effective = effective;
	p->cap_inheritable = inheritable;
	p->cap_permitted = permitted;
	p->cap_ambient &= permitted & inheritable;
	return 0;
}

/* Changing these securebits needs CAP_SETPCAP (Linux securebits_need_setpcap()). */
static bool securebits_need_setpcap(uint32_t old, unsigned long new)
{
	const unsigned long unpriv = SECURE_ALL_UNPRIVILEGED |
				     SECURE_ALL_UNPRIVILEGED << 1;
	unsigned long changed = old ^ new;

	return !changed || (changed & ~unpriv);
}

/* PR_CAP_AMBIENT: the ambient set stays within permitted & inheritable. */
static int64_t cap_prctl_ambient(process_t *p, unsigned long op,
				 unsigned long cap, unsigned long arg4,
				 unsigned long arg5)
{
	if (op == PR_CAP_AMBIENT_CLEAR_ALL)
	{
		if (cap | arg4 | arg5)
			return -EINVAL;
		p->cap_ambient = 0;
		return 0;
	}
	if (cap > CAP_LAST_CAP || arg4 || arg5)
		return -EINVAL;
	switch (op)
	{
	case PR_CAP_AMBIENT_IS_SET:
		return (p->cap_ambient >> cap) & 1;
	case PR_CAP_AMBIENT_RAISE:
		if (!((p->cap_permitted & p->cap_inheritable) >> cap & 1) ||
		    issecure(p, SECURE_NO_CAP_AMBIENT_RAISE))
			return -EPERM;
		p->cap_ambient |= 1ULL << cap;
		return 0;
	case PR_CAP_AMBIENT_LOWER:
		p->cap_ambient &= ~(1ULL << cap);
		return 0;
	default:
		return -EINVAL;
	}
}

int64_t cap_task_prctl(int option, unsigned long arg2, unsigned long arg3,
		       unsigned long arg4, unsigned long arg5)
{
	process_t *p = process_get_current();

	switch (option)
	{
	case PR_CAPBSET_READ:
		if (arg2 > CAP_LAST_CAP)
			return -EINVAL;
		return (p->cap_bset >> arg2) & 1;
	case PR_CAPBSET_DROP:
		if (!capable(CAP_SETPCAP))
			return -EPERM;
		if (arg2 > CAP_LAST_CAP)
			return -EINVAL;
		p->cap_bset &= ~(1ULL << arg2);
		return 0;
	case PR_SET_SECUREBITS:
		/* A locked bit cannot change, a lock cannot be cleared. */
		if ((((p->securebits & SECURE_ALL_LOCKS) >> 1) &
		     (p->securebits ^ arg2)) ||
		    (p->securebits & SECURE_ALL_LOCKS & ~arg2) ||
		    (arg2 & ~(unsigned long)(SECURE_ALL_LOCKS | SECURE_ALL_BITS)))
			return -EPERM;
		if (securebits_need_setpcap(p->securebits, arg2) &&
		    !capable(CAP_SETPCAP))
			return -EPERM;
		p->securebits = (uint32_t)arg2;
		return 0;
	case PR_GET_SECUREBITS:
		return p->securebits;
	case PR_GET_KEEPCAPS:
		return issecure(p, SECURE_KEEP_CAPS);
	case PR_SET_KEEPCAPS:
		if (arg2 > 1)
			return -EINVAL;
		if (issecure(p, SECURE_KEEP_CAPS_LOCKED))
			return -EPERM;
		if (arg2)
			p->securebits |= SECBIT_KEEP_CAPS;
		else
			p->securebits &= ~SECBIT_KEEP_CAPS;
		return 0;
	case PR_CAP_AMBIENT:
		return cap_prctl_ambient(p, arg2, arg3, arg4, arg5);
	default:
		return -ENOSYS;
	}
}
