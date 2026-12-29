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
#include <stdint.h>

struct process;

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
