/* SPDX-License-Identifier: GPL-3.0-only */
/**
 * IR0 Kernel — Core system software
 * Copyright (C) 2026  Iván Rodriguez
 *
 * File: util.c
 * Description: What System V shared memory, semaphores and message queues
 *              share: ids, keys, owners and permissions (Linux ipc/util.c).
 */

#include "util.h"
#include <ir0/capability.h>
#include <ir0/clock_wait.h>
#include <ir0/cred.h>
#include <ir0/errno.h>
#include <ir0/process.h>
#include <ir0/sched.h>
#include <ir0/signals.h>
#include <ir0/timekeeping.h>
#include <ir0/user_namespace.h>
#include <stdint.h>

/* An id is the slot of the object plus a generation (Linux ipc_buildid()). */
#define IPC_SLOT_BITS	15
#define IPC_SLOT_MASK	((1 << IPC_SLOT_BITS) - 1)
#define IPC_GEN_MAX	(INT32_MAX >> IPC_SLOT_BITS)

int ipc_slot(const struct ipc_object *obj)
{
	return obj->id & IPC_SLOT_MASK;
}

struct ipc_object *ipc_find(const struct ipc_ids *ids, int id, int by_slot)
{
	struct ipc_object *obj;

	if (id < 0)
		return NULL;
	for (obj = ids->objects; obj; obj = obj->next)
	{
		if (by_slot ? ipc_slot(obj) == id : obj->id == id)
			return obj;
	}
	return NULL;
}

struct ipc_object *ipc_find_key(const struct ipc_ids *ids, int key)
{
	struct ipc_object *obj;

	for (obj = ids->objects; obj; obj = obj->next)
	{
		if (obj->perm.key == key)
			return obj;
	}
	return NULL;
}

int ipc_permission(const struct ipc_object *obj, unsigned int want)
{
	const struct ir0_task_cred *cred = ir0_current_cred();
	const struct ipc64_perm *perm = &obj->perm;
	unsigned int granted = perm->mode;

	want = (want >> 6) | (want >> 3) | want;
	if (cred->euid == perm->cuid || cred->euid == perm->uid)
		granted >>= 6;
	else if (cred_in_group(cred, perm->cgid) || cred_in_group(cred, perm->gid))
		granted >>= 3;
	return !(want & ~granted & 07) ||
	       ns_capable(current_ipc_ns()->ns.user_ns, CAP_IPC_OWNER) ? 0 : -EACCES;
}

int ipc_owner(const struct ipc_object *obj)
{
	uid_t euid = ir0_current_cred()->euid;

	return euid == obj->perm.cuid || euid == obj->perm.uid ||
	       ns_capable(current_ipc_ns()->ns.user_ns, CAP_SYS_ADMIN) ? 0 : -EPERM;
}

int ipc_add(struct ipc_ids *ids, struct ipc_object *obj, int key, int flg)
{
	const struct ir0_task_cred *cred = ir0_current_cred();
	struct ipc_object **link = &ids->objects;
	int slot = 0;

	while (*link && ipc_slot(*link) == slot)
	{
		link = &(*link)->next;
		slot++;
	}
	if (slot >= ids->max)
		return -ENOSPC;
	obj->id = (ids->generation << IPC_SLOT_BITS) | slot;
	ids->generation = ids->generation == IPC_GEN_MAX ? 0 :
							  ids->generation + 1;
	obj->perm.key = key;
	obj->perm.uid = cred->euid;
	obj->perm.cuid = cred->euid;
	obj->perm.gid = cred->egid;
	obj->perm.cgid = cred->egid;
	obj->perm.mode = (unsigned int)flg & IPC_PERM_MASK;
	obj->perm.seq = (unsigned short)(obj->id >> IPC_SLOT_BITS);
	obj->next = *link;
	obj->ids = ids;
	*link = obj;
	return obj->id;
}

void ipc_remove(struct ipc_object *obj)
{
	struct ipc_object **link = &obj->ids->objects;

	while (*link != obj)
		link = &(*link)->next;
	*link = obj->next;
}

int ipc_set_perm(struct ipc_object *obj, const struct ipc64_perm *in)
{
	uint32_t uid = make_kuid(current_user_ns(), in->uid);
	uint32_t gid = make_kgid(current_user_ns(), in->gid);

	if (uid == UINT32_MAX || gid == UINT32_MAX)
		return -EINVAL;
	obj->perm.uid = uid;
	obj->perm.gid = gid;
	obj->perm.mode = (obj->perm.mode & ~IPC_PERM_MASK) |
			 (in->mode & IPC_PERM_MASK);
	return 0;
}

struct ipc64_perm ipc_perm_user(const struct ipc_object *obj)
{
	const struct user_namespace *ns = current_user_ns();
	struct ipc64_perm out = obj->perm;

	out.uid = from_kuid_munged(ns, out.uid);
	out.gid = from_kgid_munged(ns, out.gid);
	out.cuid = from_kuid_munged(ns, out.cuid);
	out.cgid = from_kgid_munged(ns, out.cgid);
	return out;
}

int ipc_last_slot(const struct ipc_ids *ids)
{
	const struct ipc_object *obj;
	int last = 0;

	for (obj = ids->objects; obj; obj = obj->next)
		last = ipc_slot(obj);
	return last;
}

int ipc_sleep(const volatile int *status, int timed, uint64_t deadline_ns)
{
	process_t *proc = process_get_current();
	int ret = 0;

	if (timed)
		ir0_clock_wait_arm(proc, deadline_ns);
	for (;;)
	{
		/* BLOCKED before the tests: a wake in between makes us READY. */
		set_current_state(PROCESS_BLOCKED);
		if (*status != IPC_SLEEPING)
			break;
		if (timed && ktime_get_ns() >= deadline_ns)
		{
			ret = -EAGAIN;
			break;
		}
		if (signal_pending(proc))
		{
			ret = -EINTR;
			break;
		}
		if (timed && !ir0_clock_wait_armed(proc))
			ir0_clock_wait_arm(proc, deadline_ns);
		if (proc->state == PROCESS_BLOCKED)
			schedule();
	}
	__set_current_state(PROCESS_RUNNING);
	if (timed)
		ir0_clock_wait_disarm(proc);
	return ret;
}
