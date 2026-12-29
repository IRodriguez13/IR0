/* SPDX-License-Identifier: GPL-3.0-only */
/**
 * IR0 Kernel — Core system software
 * Copyright (C) 2026  Iván Rodriguez
 *
 * This file is part of the IR0 Operating System.
 * Distributed under the terms of the GNU General Public License v3.0.
 * See the LICENSE file in the project root for full license information.
 *
 * File: user_namespace.c
 * Description: User namespaces and the capabilities a task has over them
 *              (Linux kernel/user_namespace.c, security/commoncap.c).
 */

/* SPDX-License-Identifier: GPL-3.0-only */

#include <ir0/capability.h>
#include <ir0/kmem.h>
#include <ir0/process.h>
#include <ir0/user_namespace.h>

struct user_namespace init_user_ns = {
	.count = { ATOMIC_INIT(1) },
	.ns = { .inum = PROC_USER_INIT_INO },
};

struct user_namespace *get_user_ns(struct user_namespace *ns)
{
	refcount_inc(&ns->count);
	return ns;
}

void put_user_ns(struct user_namespace *ns)
{
	while (ns && refcount_dec_and_test(&ns->count))
	{
		struct user_namespace *parent = ns->parent;

		kfree(ns);
		ns = parent;
	}
}

bool task_ns_capable(const process_t *p, const struct user_namespace *ns,
		     int cap)
{
	const struct user_namespace *own = p->user_ns;

	if (!cap_valid(cap))
		return false;
	for (; ns; ns = ns->parent)
	{
		if (ns == own)
			return (p->cap_effective & (1ULL << cap)) != 0;
		if (ns->level <= own->level)
			return false;
		if (ns->parent == own && ns->owner == p->euid)
			return true;
	}
	return false;
}

bool ns_capable(const struct user_namespace *ns, int cap)
{
	const process_t *p = process_get_current();

	/* Boot code before the first task runs with every capability. */
	return p ? task_ns_capable(p, ns, cap) : cap_valid(cap);
}
