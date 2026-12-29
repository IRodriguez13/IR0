/* SPDX-License-Identifier: GPL-3.0-only */
/**
 * IR0 Kernel — Core system software
 * Copyright (C) 2026  Iván Rodriguez
 *
 * This file is part of the IR0 Operating System.
 * Distributed under the terms of the GNU General Public License v3.0.
 * See the LICENSE file in the project root for full license information.
 *
 * File: pid_namespace.h
 * Description: PID namespaces (Linux include/linux/pid_namespace.h): the
 *              numbers a task has in each namespace it is seen from
 *              (kernel/process/pid_namespace.c).
 */

#ifndef _IR0_PID_NAMESPACE_H
#define _IR0_PID_NAMESPACE_H

#include <ir0/nsproxy.h>
#include <ir0/types.h>

/* Linux MAX_PID_NS_LEVEL: a deeper CLONE_NEWPID is ENOSPC. */
#define MAX_PID_NS_LEVEL 32

struct user_namespace;
struct process;

/*
 * Linux struct pid_namespace. The kernel keeps a task's number in the
 * initial namespace in task.pid (with tgid, ppid, pgid and sid in the same
 * numbering); a task of a level-n namespace also has one number in each
 * of the n namespaces below its ancestors, which the system calls show.
 */
struct pid_namespace
{
	refcount_t count;
	struct ns_common ns;
	unsigned int level;
	struct pid_namespace *parent; /* referenced; NULL for init_pid_ns */
	pid_t last_pid; /* registry lock */
	/* Its init (number 1), by its initial number; 0 before it exists. */
	pid_t child_reaper;
	/* Its init exited: no task gets a number in it any more. */
	uint8_t dead;
};

extern struct pid_namespace init_pid_ns;
extern const struct proc_ns_operations pidns_operations;
extern const struct proc_ns_operations pidns_for_children_operations;

void get_pid_ns(struct pid_namespace *ns);
void put_pid_ns(struct pid_namespace *ns);
/*
 * Linux copy_pid_ns(): *@out is @old referenced or, with CLONE_NEWPID in
 * @flags, a child of @active, the caller's own namespace. 0, -EINVAL
 * (@old is not @active: an unshare(CLONE_NEWPID) still to be used),
 * -ENOSPC (MAX_PID_NS_LEVEL) or -ENOMEM.
 */
int copy_pid_ns(unsigned long flags, struct user_namespace *user_ns,
		struct pid_namespace *active,
		struct pid_namespace *old, struct pid_namespace **out);

/* The namespace @p's own numbers come from (Linux task_active_pid_ns()). */
struct pid_namespace *task_active_pid_ns(const struct process *p);
/* @p's number in @ns, 0 when @ns does not see it (Linux task_pid_nr_ns()). */
pid_t task_pid_nr_ns(const struct process *p, const struct pid_namespace *ns);
/* @p's number as the caller sees it (Linux task_pid_vnr()). */
pid_t task_pid_vnr(const struct process *p);
/*
 * The number in @ns of the task with initial number @nr (Linux
 * pid_nr_ns()), 0 when @ns does not see it. Registry lock held.
 */
pid_t pid_nr_ns_locked(pid_t nr, const struct pid_namespace *ns);
/* The same, taking the registry lock. */
pid_t pid_nr_ns(pid_t nr, const struct pid_namespace *ns);
/* The same in the caller's namespace (Linux pid_vnr()). */
pid_t pid_vnr_locked(pid_t nr);
pid_t pid_vnr(pid_t nr);
/*
 * The task with number @nr in @ns (Linux find_task_by_pid_ns()), or NULL.
 * Registry lock held, as long as the task is used.
 */
struct process *find_task_by_pid_ns(pid_t nr, const struct pid_namespace *ns);
/*
 * The initial number of the task @ns calls @nr, or 0; the second takes the
 * registry lock.
 */
pid_t pid_from_nr_ns_locked(pid_t nr, const struct pid_namespace *ns);
pid_t pid_from_nr_ns(pid_t nr, const struct pid_namespace *ns);
/* The same for the caller's namespace. Registry lock held by the first. */
pid_t pid_from_vnr_locked(pid_t nr);
pid_t pid_from_vnr(pid_t nr);

/*
 * fork/clone: @child, whose initial number is set, joins @ns, the
 * caller's pid_ns_for_children, with a number in it and in each ancestor
 * (Linux alloc_pid()). The first is its init. 0, or -ENOMEM when its init
 * already exited or every number is in use.
 */
int attach_pid_ns(struct process *child, struct pid_namespace *ns);
/*
 * Linux exchange_tids(): @a and @b, threads of one group, swap their
 * numbers in every namespace (de_thread()). Registry lock held.
 */
void exchange_tids(struct process *a, struct process *b);
/* The last reference to @p drops its numbers. */
void detach_pid_ns(struct process *p);
/*
 * Linux zap_pid_ns_processes(): @dying, the last thread of its namespace's
 * init, kills every other task of it and waits until they are gone.
 */
void zap_pid_ns_processes(struct process *dying);
/*
 * Linux SIGNAL_UNKILLABLE: @t is an init that drops @sig unless it has a
 * handler for it. The init of a child namespace takes SIGKILL and SIGSTOP
 * from a task of an ancestor namespace. Registry lock held.
 */
int pid_ns_init_protected(const struct process *t, int sig);

#endif /* _IR0_PID_NAMESPACE_H */
