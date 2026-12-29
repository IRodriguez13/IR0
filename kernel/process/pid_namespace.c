/* SPDX-License-Identifier: GPL-3.0-only */
/**
 * IR0 Kernel — Core system software
 * Copyright (C) 2026  Iván Rodriguez
 *
 * This file is part of the IR0 Operating System.
 * Distributed under the terms of the GNU General Public License v3.0.
 * See the LICENSE file in the project root for full license information.
 *
 * File: pid_namespace.c
 * Description: Linux kernel/pid_namespace.c and the namespace half of
 *              kernel/pid.c: the number a task has in each namespace that
 *              sees it, the init of a namespace, and its end.
 */

#include "process_internal.h"
#include <ir0/pid_namespace.h>
#include <ir0/clock.h>
#include <ir0/kmem.h>
#include <ir0/signals.h>
#include <ir0/user_namespace.h>

struct pid_namespace init_pid_ns = {
	.count = { ATOMIC_INIT(1) },
	.ns = { .inum = PROC_PID_INIT_INO, .ops = &pidns_operations,
	        .user_ns = &init_user_ns },
	.child_reaper = 1,
};

void get_pid_ns(struct pid_namespace *ns)
{
	refcount_inc(&ns->count);
}

void put_pid_ns(struct pid_namespace *ns)
{
	while (ns && ns != &init_pid_ns && refcount_dec_and_test(&ns->count))
	{
		struct pid_namespace *parent = ns->parent;

		ns_common_free(&ns->ns);
		kfree(ns);
		ns = parent;
	}
}

int copy_pid_ns(unsigned long flags, struct user_namespace *user_ns,
		struct pid_namespace *active,
		struct pid_namespace *old, struct pid_namespace **out)
{
	struct pid_namespace *ns;
	int ret;

	if (!(flags & CLONE_NEWPID))
	{
		get_pid_ns(old);
		*out = old;
		return 0;
	}
	/* Linux copy_pid_ns(): only from the caller's own namespace. */
	if (old != active)
		return -EINVAL;
	if (active->level + 1 > MAX_PID_NS_LEVEL)
		return -ENOSPC;
	ns = kcalloc(1, sizeof(*ns));
	if (!ns)
		return -ENOMEM;
	ret = ns_common_init(&ns->ns, &pidns_operations, user_ns);
	if (ret != 0)
	{
		kfree(ns);
		return ret;
	}
	refcount_set(&ns->count, 1);
	ns->level = active->level + 1;
	get_pid_ns(active);
	ns->parent = active;
	*out = ns;
	return 0;
}

struct pid_namespace *task_active_pid_ns(const process_t *p)
{
	return p && p->pid_ns ? p->pid_ns : &init_pid_ns;
}

pid_t task_pid_nr_ns(const process_t *p, const struct pid_namespace *ns)
{
	const struct pid_namespace *own = task_active_pid_ns(p);
	unsigned int level;

	if (!ns || ns->level == 0)
		return p->task.pid;
	if (ns->level > own->level)
		return 0;
	for (level = own->level; level > ns->level; level--)
		own = own->parent;
	return own == ns ? p->pid_nrs[ns->level - 1] : 0;
}

pid_t task_pid_vnr(const process_t *p)
{
	return task_pid_nr_ns(p, task_active_pid_ns(process_get_current()));
}

process_t *find_task_by_pid_ns(pid_t nr, const struct pid_namespace *ns)
{
	process_t *p;

	if (nr <= 0)
		return NULL;
	for (p = process_list; p; p = p->next)
	{
		if (task_pid_nr_ns(p, ns) == nr)
			return p;
	}
	return NULL;
}

pid_t pid_nr_ns_locked(pid_t nr, const struct pid_namespace *ns)
{
	process_t *p;

	if (ns->level == 0 || nr <= 0)
		return nr;
	p = find_task_by_pid_ns(nr, &init_pid_ns);
	return p ? task_pid_nr_ns(p, ns) : 0;
}

pid_t pid_vnr_locked(pid_t nr)
{
	return pid_nr_ns_locked(nr, task_active_pid_ns(process_get_current()));
}

pid_t pid_nr_ns(pid_t nr, const struct pid_namespace *ns)
{
	uint64_t flags;
	pid_t ret;

	if (ns->level == 0)
		return nr;
	flags = process_registry_lock();
	ret = pid_nr_ns_locked(nr, ns);
	process_registry_unlock(flags);
	return ret;
}

pid_t pid_vnr(pid_t nr)
{
	return pid_nr_ns(nr, task_active_pid_ns(process_get_current()));
}

pid_t pid_from_nr_ns_locked(pid_t nr, const struct pid_namespace *ns)
{
	process_t *p;

	if (ns->level == 0 || nr <= 0)
		return nr;
	p = find_task_by_pid_ns(nr, ns);
	return p ? p->task.pid : 0;
}

pid_t pid_from_nr_ns(pid_t nr, const struct pid_namespace *ns)
{
	uint64_t flags;
	pid_t ret;

	if (ns->level == 0)
		return nr;
	flags = process_registry_lock();
	ret = pid_from_nr_ns_locked(nr, ns);
	process_registry_unlock(flags);
	return ret;
}

pid_t pid_from_vnr_locked(pid_t nr)
{
	return pid_from_nr_ns_locked(nr,
				     task_active_pid_ns(process_get_current()));
}

pid_t pid_from_vnr(pid_t nr)
{
	return pid_from_nr_ns(nr, task_active_pid_ns(process_get_current()));
}

/*
 * The next free number of @ns (Linux alloc_pid(): past RESERVED_PIDS
 * once the numbers wrapped), or 0 when all are in use. Registry lock held.
 */
static pid_t pid_ns_next_nr(struct pid_namespace *ns)
{
	pid_t min = ns->last_pid >= RESERVED_PIDS ? RESERVED_PIDS : 1;
	pid_t nr = ns->last_pid + 1;
	pid_t tries;

	for (tries = 0; tries < (pid_t)pid_max; tries++, nr++)
	{
		if (nr >= (pid_t)pid_max || nr < min)
			nr = min;
		if (!find_task_by_pid_ns(nr, ns))
		{
			ns->last_pid = nr;
			return nr;
		}
	}
	return 0;
}

int attach_pid_ns(process_t *child, struct pid_namespace *ns)
{
	struct pid_namespace *level_ns;
	pid_t *nrs = NULL;
	uint64_t flags;
	int ret = 0;

	if (ns->level > 0)
	{
		nrs = kcalloc(ns->level, sizeof(*nrs));
		if (!nrs)
			return -ENOMEM;
	}
	flags = process_registry_lock();
	for (level_ns = ns; level_ns->level > 0; level_ns = level_ns->parent)
	{
		pid_t nr = level_ns->dead ? 0 : pid_ns_next_nr(level_ns);

		if (!nr)
		{
			ret = -ENOMEM;
			break;
		}
		nrs[level_ns->level - 1] = nr;
	}
	if (ret == 0 && ns->level > 0 && nrs[ns->level - 1] == 1)
		ns->child_reaper = child->task.pid;
	process_registry_unlock(flags);
	if (ret != 0)
	{
		kfree(nrs);
		return ret;
	}
	get_pid_ns(ns);
	child->pid_ns = ns;
	child->pid_nrs = nrs;
	return 0;
}

void exchange_tids(process_t *a, process_t *b)
{
	pid_t pid = a->task.pid;
	pid_t *nrs = a->pid_nrs;

	a->task.pid = b->task.pid;
	b->task.pid = pid;
	a->pid_nrs = b->pid_nrs;
	b->pid_nrs = nrs;
}

void detach_pid_ns(process_t *p)
{
	kfree(p->pid_nrs);
	p->pid_nrs = NULL;
	put_pid_ns(p->pid_ns);
	p->pid_ns = NULL;
}

void zap_pid_ns_processes(process_t *dying)
{
	struct pid_namespace *ns = task_active_pid_ns(dying);
	process_t *p;
	uint64_t flags;
	int left;

	if (ns->level == 0 || ns->child_reaper != dying->tgid)
		return;
	flags = process_registry_lock();
	for (p = process_list; p; p = p->next)
	{
		if (p != dying && p->tgid == dying->tgid && !process_is_zombie(p))
			break;
	}
	/* Linux find_alive_thread(): another thread of init carries on. */
	if (!p)
		ns->dead = 1;
	process_registry_unlock(flags);
	if (!ns->dead)
		return;
	do
	{
		left = 0;
		flags = process_registry_lock();
		for (p = process_list; p; p = p->next)
		{
			if (p->tgid == dying->tgid || !task_pid_nr_ns(p, ns))
				continue;
			left++;
			if (!process_is_zombie(p))
				(void)send_signal_locked(SIGKILL, NULL, p, 1);
		}
		process_registry_unlock(flags);
		/* Their orphans are init's: it reaps them as they end. */
		process_reap_zombie_children(dying);
		if (left)
		{
			/* Linux: init's own pending signals do not end this wait. */
			signal_flush(dying, ~0ULL);
			(void)clock_sleep(1);
		}
	} while (left);
}

int pid_ns_init_protected(const process_t *t, int sig)
{
	const struct pid_namespace *ns = task_active_pid_ns(t);
	process_t *sender = process_get_current();

	if (t->task.pid == 1)
		return 1;
	if (ns->level == 0 || t->tgid != ns->child_reaper)
		return 0;
	/* Linux sig_task_ignored(): from an ancestor, SIGKILL and SIGSTOP go. */
	return !(sender && !task_pid_nr_ns(sender, ns) &&
		 (sig == SIGKILL || sig == SIGSTOP));
}

static struct ns_common *pidns_get(process_t *task)
{
	struct pid_namespace *ns = task_active_pid_ns(task);

	get_pid_ns(ns);
	return &ns->ns;
}

static struct ns_common *pidns_for_children_get(process_t *task)
{
	struct nsproxy *nsproxy = task_get_nsproxy(task);
	struct pid_namespace *ns;

	if (!nsproxy)
		return NULL;
	/* Linux: a namespace without its init yet has no link. */
	ns = nsproxy->pid_ns_for_children;
	if (ns->level > 0 && !ns->child_reaper)
		ns = NULL;
	else
		get_pid_ns(ns);
	put_nsproxy(nsproxy);
	return ns ? &ns->ns : NULL;
}

static void pidns_put(struct ns_common *ns)
{
	put_pid_ns(ns_container(ns, struct pid_namespace));
}

/*
 * Linux pidns_install(): the caller's children are made in @new, which
 * must be its own namespace or one below it.
 */
static int pidns_install(struct nsproxy *nsproxy, struct ns_common *new)
{
	struct pid_namespace *ns = ns_container(new, struct pid_namespace);
	struct pid_namespace *active = task_active_pid_ns(process_get_current());
	struct pid_namespace *ancestor = ns;

	if (ns->level < active->level)
		return -EINVAL;
	while (ancestor->level > active->level)
		ancestor = ancestor->parent;
	if (ancestor != active)
		return -EINVAL;
	get_pid_ns(ns);
	put_pid_ns(nsproxy->pid_ns_for_children);
	nsproxy->pid_ns_for_children = ns;
	return 0;
}

const struct proc_ns_operations pidns_operations = {
	.name = "pid",
	.type = CLONE_NEWPID,
	.get = pidns_get,
	.put = pidns_put,
	.install = pidns_install,
};

const struct proc_ns_operations pidns_for_children_operations = {
	.name = "pid_for_children",
	.type = CLONE_NEWPID,
	.get = pidns_for_children_get,
	.put = pidns_put,
	.install = pidns_install,
};
