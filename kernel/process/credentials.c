/* SPDX-License-Identifier: GPL-3.0-only */
/**
 * IR0 Kernel — Core system software
 * Copyright (C) 2026  Iván Rodriguez
 *
 * This file is part of the IR0 Operating System.
 * Distributed under the terms of the GNU General Public License v3.0.
 * See the LICENSE file in the project root for full license information.
 *
 * File: credentials.c
 * Description: Current-task credential accessors.
 */

#include <ir0/process.h>
#include <ir0/capability.h>
#include <ir0/cred.h>
#include <ir0/user_namespace.h>
#include <linux/securebits.h>

const struct ir0_task_cred *ir0_current_cred(void)
{
	static const struct ir0_task_cred boot_root = {
		.umask = 0022,
		.cap_effective = CAP_VALID_MASK,
	};
	process_t *p = process_get_current();
	struct ir0_task_cred *cred;

	if (!p)
		return &boot_root;
	/* The task's own copy: other CPUs look at theirs at the same time. */
	cred = &p->cred_view;
	cred->uid = (uid_t)p->uid;
	cred->gid = (gid_t)p->gid;
	cred->euid = (uid_t)p->euid;
	cred->egid = (gid_t)p->egid;
	cred->umask = (mode_t)p->umask;
	cred->pid = p->task.pid;
	cred->groups = p->groups;
	cred->ngroups = (int)p->ngroups;
	/* Files belong to the initial namespace: no other has power over them. */
	cred->cap_effective = p->user_ns == &init_user_ns ? p->cap_effective : 0;
	return cred;
}

pid_t ir0_current_pid(void)
{
    const struct ir0_task_cred *c;

    c = ir0_current_cred();
    return c ? c->pid : (pid_t)0;
}

void access_override_creds(struct ir0_task_cred *cred)
{
	const process_t *p = process_get_current();

	*cred = *ir0_current_cred();
	cred->euid = cred->uid;
	cred->egid = cred->gid;
	if (p && p->user_ns == &init_user_ns &&
	    !(p->securebits & issecure_mask(SECURE_NO_SETUID_FIXUP)))
		cred->cap_effective = p->uid == ROOT_UID ? p->cap_permitted : 0;
}
