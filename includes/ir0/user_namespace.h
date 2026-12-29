/* SPDX-License-Identifier: GPL-3.0-only */
/**
 * IR0 Kernel — Core system software
 * Copyright (C) 2026  Iván Rodriguez
 *
 * This file is part of the IR0 Operating System.
 * Distributed under the terms of the GNU General Public License v3.0.
 * See the LICENSE file in the project root for full license information.
 *
 * File: user_namespace.h
 * Description: User namespaces (Linux include/linux/user_namespace.h). A
 *              task's capabilities are over the namespace it is in and those
 *              below. The ids the kernel keeps are those of the initial one.
 */

/* SPDX-License-Identifier: GPL-3.0-only */

#pragma once

#include <ir0/nsproxy.h>
#include <ir0/refcount.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

struct process;

/* Lines of a uid_map or gid_map (Linux UID_GID_MAP_MAX_EXTENTS). */
#define UID_GID_MAP_MAX_EXTENTS 340

/* @count ids from @first in the namespace are those from @lower_first. */
struct uid_gid_extent
{
	uint32_t first;
	uint32_t lower_first;
	uint32_t count;
};

/*
 * kernel/nsproxy/idmap.rs. An id with no counterpart is (uint32_t)-1.
 * idmap_down(): out of the namespace, when all of @id to @id + @count - 1 are
 * in one extent. idmap_up(): into it. idmap_parse(): the extents of @text into
 * @map, how many or -EINVAL. idmap_compose(): the outer ids of @map, which are
 * of the parent, become those of the initial namespace, or -EPERM.
 */
uint32_t idmap_down(const struct uid_gid_extent *map, size_t n, uint32_t id,
		    uint32_t count);
uint32_t idmap_up(const struct uid_gid_extent *map, size_t n, uint32_t id);
int idmap_parse(const char *text, size_t len, struct uid_gid_extent *map,
		size_t cap);
int idmap_compose(struct uid_gid_extent *map, size_t n,
		  const struct uid_gid_extent *parent, size_t parent_n);

struct user_namespace
{
	refcount_t count;
	struct ns_common ns;
	struct user_namespace *parent; /* referenced; NULL for init_user_ns */
	unsigned int level;
	/* The effective ids of who made it, who has every capability in it. */
	uint32_t owner;
	uint32_t group;
};

extern struct user_namespace init_user_ns;

struct user_namespace *get_user_ns(struct user_namespace *ns);
void put_user_ns(struct user_namespace *ns);

/*
 * Linux cap_capable(): do the effective capabilities of @p have @cap over
 * @ns? A namespace @p is not in, nor above of, gives none.
 */
bool task_ns_capable(const struct process *p, const struct user_namespace *ns,
		     int cap);
/* Linux ns_capable(): the same for the caller. */
bool ns_capable(const struct user_namespace *ns, int cap);
