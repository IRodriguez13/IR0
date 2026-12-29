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
#include <ir0/errno.h>
#include <ir0/kmem.h>
#include <ir0/process.h>
#include <ir0/user_namespace.h>

/* Every id but (uint32_t)-1 is itself. */
static struct uid_gid_extent identity = { 0, 0, UINT32_MAX };

struct user_namespace init_user_ns = {
	.count = { ATOMIC_INIT(1) },
	.ns = { .inum = PROC_USER_INIT_INO },
	.uid_map = { &identity, ATOMIC_INIT(1) },
	.gid_map = { &identity, ATOMIC_INIT(1) },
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

		kfree(ns->uid_map.extent);
		kfree(ns->gid_map.extent);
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

struct user_namespace *current_user_ns(void)
{
	const process_t *p = process_get_current();

	return p ? p->user_ns : &init_user_ns;
}

static uint32_t map_down(const struct uid_gid_map *map, uint32_t id)
{
	return idmap_down(map->extent, (size_t)atomic_read_acquire(&map->nr),
			  id, 1);
}

static uint32_t map_up(const struct uid_gid_map *map, uint32_t id)
{
	return idmap_up(map->extent, (size_t)atomic_read_acquire(&map->nr), id);
}

static uint32_t munge(uint32_t id)
{
	return id == UINT32_MAX ? OVERFLOW_ID : id;
}

uint32_t make_kuid(const struct user_namespace *ns, uint32_t id)
{
	return ns == &init_user_ns ? id : map_down(&ns->uid_map, id);
}

uint32_t make_kgid(const struct user_namespace *ns, uint32_t id)
{
	return ns == &init_user_ns ? id : map_down(&ns->gid_map, id);
}

uint32_t from_kuid(const struct user_namespace *ns, uint32_t id)
{
	return ns == &init_user_ns ? id : map_up(&ns->uid_map, id);
}

uint32_t from_kgid(const struct user_namespace *ns, uint32_t id)
{
	return ns == &init_user_ns ? id : map_up(&ns->gid_map, id);
}

uint32_t from_kuid_munged(const struct user_namespace *ns, uint32_t id)
{
	return munge(from_kuid(ns, id));
}

uint32_t from_kgid_munged(const struct user_namespace *ns, uint32_t id)
{
	return munge(from_kgid(ns, id));
}

int current_make_kuid(uint32_t *id)
{
	if (*id == UINT32_MAX)
		return 0;
	*id = make_kuid(current_user_ns(), *id);
	return *id == UINT32_MAX ? -EINVAL : 0;
}

int current_make_kgid(uint32_t *id)
{
	if (*id == UINT32_MAX)
		return 0;
	*id = make_kgid(current_user_ns(), *id);
	return *id == UINT32_MAX ? -EINVAL : 0;
}
