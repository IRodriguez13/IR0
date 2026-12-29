/* SPDX-License-Identifier: GPL-3.0-only */
/**
 * IR0 Kernel — Core system software
 * Copyright (C) 2026  Iván Rodriguez
 *
 * This file is part of the IR0 Operating System.
 * Distributed under the terms of the GNU General Public License v3.0.
 * See the LICENSE file in the project root for full license information.
 *
 * File: nsproxy.c
 * Description: Linux kernel/nsproxy.c: the nsproxy of each task, the
 *              namespaces clone(2) makes, and unshare(2).
 */

#include <ir0/nsproxy.h>
#include <ir0/capability.h>
#include <ir0/errno.h>
#include <ir0/file.h>
#include <ir0/files_struct.h>
#include <ir0/fs_struct.h>
#include <ir0/ipc_namespace.h>
#include <ir0/kmem.h>
#include <ir0/mnt_namespace.h>
#include <ir0/net_namespace.h>
#include <ir0/pid_namespace.h>
#include <ir0/pidfd.h>
#include <ir0/process.h>
#include <ir0/process_domains.h>
#include <ir0/spinlock.h>
#include <ir0/sysv_sem.h>
#include <ir0/user_namespace.h>
#include <ir0/utsname.h>
#include "nsproxy_syscalls.h"

/* Every CLONE_NEW* flag Linux knows, IR0's or not. */
#define NS_ALL_FLAGS                                                       \
	(CLONE_NEWNS | CLONE_NEWCGROUP | CLONE_NEWUTS | CLONE_NEWIPC |     \
	 CLONE_NEWUSER | CLONE_NEWPID | CLONE_NEWNET | CLONE_NEWTIME)
/* The entries of /proc/<pid>/ns. */
#define NS_ENTRIES 7
/* The flags unshare(2) takes (Linux check_unshare_flags()). */
#define UNSHARE_VALID_FLAGS                                                \
	(CLONE_THREAD | CLONE_FS | CLONE_SIGHAND | CLONE_VM | CLONE_FILES |  \
	 CLONE_SYSVSEM | NS_ALL_FLAGS)

struct nsproxy init_nsproxy = {
	.count = { ATOMIC_INIT(1) },
	.uts_ns = &init_uts_ns,
	.ipc_ns = &init_ipc_ns,
	.mnt_ns = &init_mnt_ns,
	.pid_ns_for_children = &init_pid_ns,
	.net_ns = &init_net,
};

static ir0_spinlock_t ns_inum_lock = IR0_SPINLOCK_INIT(IR0_LOCK_SUBSYS);
/* Past the initial namespaces' own. */
static unsigned int ns_next_inum = PROC_NET_INIT_INO + 1;

int ns_common_init(struct ns_common *ns, const struct proc_ns_operations *ops,
		   struct user_namespace *user_ns)
{
	unsigned long flags = ir0_spin_lock_irqsave(&ns_inum_lock);
	int ret = 0;

	/* Past 0xFFFFFFFF the counter is 0 again: no number is left. */
	if (ns_next_inum < PROC_DYNAMIC_FIRST)
		ret = -ENOSPC;
	else
		ns->inum = ns_next_inum++;
	ir0_spin_unlock_irqrestore(&ns_inum_lock, flags);
	if (ret != 0)
		return ret;
	ns->ops = ops;
	ns->user_ns = get_user_ns(user_ns);
	return 0;
}

void ns_common_free(struct ns_common *ns)
{
	put_user_ns(ns->user_ns);
	ns->user_ns = NULL;
}

struct nsproxy *task_get_nsproxy(process_t *p)
{
	struct nsproxy *ns;
	unsigned long flags = task_lock(p);

	ns = p->nsproxy;
	if (ns)
		refcount_inc(&ns->count);
	task_unlock(p, flags);
	return ns;
}

struct nsproxy *current_nsproxy(void)
{
	process_t *cur = process_get_current();

	/* Only the task itself changes its nsproxy: it needs no lock here. */
	return cur && cur->nsproxy ? cur->nsproxy : &init_nsproxy;
}

static void free_nsproxy(struct nsproxy *ns)
{
	if (ns->uts_ns)
		put_uts_ns(ns->uts_ns);
	if (ns->ipc_ns)
		put_ipc_ns(ns->ipc_ns);
	if (ns->mnt_ns)
		put_mnt_ns(ns->mnt_ns);
	put_pid_ns(ns->pid_ns_for_children);
	put_net(ns->net_ns);
	kfree(ns);
}

void put_nsproxy(struct nsproxy *ns)
{
	if (ns && refcount_dec_and_test(&ns->count))
		free_nsproxy(ns);
}

/*
 * Linux create_new_namespaces(): a new nsproxy with @old's namespaces, a
 * new one of each kind in @flags, of @user_ns. @new_fs is the fs_struct of
 * the task that will use it, for a new mount namespace.
 */
static int create_new_namespaces(unsigned long flags, struct nsproxy *old,
				 struct user_namespace *user_ns,
				 struct fs_struct *new_fs,
				 struct nsproxy **out)
{
	struct nsproxy *ns = kcalloc(1, sizeof(*ns));
	int ret;

	if (!ns)
		return -ENOMEM;
	refcount_set(&ns->count, 1);
	ret = copy_utsname(flags, user_ns, old->uts_ns, &ns->uts_ns);
	if (ret == 0)
		ret = copy_ipcs(flags, user_ns, old->ipc_ns, &ns->ipc_ns);
	if (ret == 0)
		ret = copy_mnt_ns(flags, user_ns, old->mnt_ns, new_fs, &ns->mnt_ns);
	if (ret == 0)
		ret = copy_pid_ns(flags, user_ns,
				  task_active_pid_ns(process_get_current()),
				  old->pid_ns_for_children,
				  &ns->pid_ns_for_children);
	if (ret == 0)
		ret = copy_net_ns(flags, user_ns, old->net_ns, &ns->net_ns);
	if (ret != 0)
	{
		free_nsproxy(ns);
		return ret;
	}
	*out = ns;
	return 0;
}

int clone_ns_flags_check(unsigned long flags)
{
	/*
	 * Linux copy_process(): a new mount table needs a root of its own, and
	 * nobody outside a user namespace shares the root of one inside.
	 */
	if ((flags & CLONE_FS) && (flags & (CLONE_NEWNS | CLONE_NEWUSER)))
		return -EINVAL;
	/*
	 * Linux copy_namespaces(): the sets of the old namespace are out of
	 * reach in the new one, so their undo list cannot be shared.
	 */
	if ((flags & (CLONE_NEWIPC | CLONE_SYSVSEM)) ==
	    (CLONE_NEWIPC | CLONE_SYSVSEM))
		return -EINVAL;
	/*
	 * A thread is in its group's pid namespace: not in a new one, nor
	 * while the caller's children go to another (unshare, setns).
	 */
	if ((flags & CLONE_THREAD) &&
	    ((flags & (CLONE_NEWPID | CLONE_NEWUSER)) ||
	     current_nsproxy()->pid_ns_for_children !=
		     task_active_pid_ns(process_get_current())))
		return -EINVAL;
	if (!(flags & NS_ALL_FLAGS))
		return 0;
	/* Whoever makes a user namespace may make the others in it. */
	if (flags & CLONE_NEWUSER)
	{
		int ret = create_user_ns_check();

		if (ret != 0)
			return ret;
	}
	else if (!ns_capable(current_user_ns(), CAP_SYS_ADMIN))
	{
		return -EPERM;
	}
	/* Linux without CONFIG_<kind>_NS: the kinds IR0 has not are EINVAL. */
	if (flags & NS_ALL_FLAGS & ~(NS_CLONE_FLAGS | CLONE_NEWUSER))
		return -EINVAL;
	return 0;
}

int copy_namespaces(unsigned long flags, process_t *child, process_t *parent)
{
	struct nsproxy *old = parent && parent->nsproxy ? parent->nsproxy
							: &init_nsproxy;
	struct nsproxy *ns;
	int ret;

	if (!(flags & NS_CLONE_FLAGS))
	{
		refcount_inc(&old->count);
		child->nsproxy = old;
		return 0;
	}
	ret = create_new_namespaces(flags, old, child->user_ns, child->fs, &ns);
	if (ret != 0)
		return ret;
	child->nsproxy = ns;
	return 0;
}

/* Linux switch_task_namespaces(): @p's nsproxy becomes @new. */
static void switch_task_namespaces(process_t *p, struct nsproxy *new)
{
	struct nsproxy *old;
	unsigned long flags = task_lock(p);

	old = p->nsproxy;
	p->nsproxy = new;
	task_unlock(p, flags);
	put_nsproxy(old);
}

void exit_task_namespaces(process_t *p)
{
	switch_task_namespaces(p, NULL);
}

/* Linux ns_entries[], in its order. */
static const struct proc_ns_operations *const ns_entries[NS_ENTRIES] = {
	&ipcns_operations,
	&mntns_operations,
	&netns_operations,
	&pidns_operations,
	&pidns_for_children_operations,
	&userns_operations,
	&utsns_operations,
};

const struct proc_ns_operations *ns_entry_at(size_t i)
{
	return i < sizeof(ns_entries) / sizeof(ns_entries[0]) ? ns_entries[i]
							      : NULL;
}

/*
 * Linux mntns_install(), the part of the task: an fs_struct of its own,
 * which moves to the root of the namespace it joins.
 */
static int setns_mnt_check(process_t *cur)
{
	if (!ns_capable(current_user_ns(), CAP_SYS_CHROOT))
		return -EPERM;
	return cur->fs && refcount_read(&cur->fs->users) > 1 ? -EINVAL : 0;
}

static void setns_mnt_root(void)
{
	struct path root;

	if (kern_path("/", &root) != 0)
		return;
	set_fs_root(&root);
	set_fs_pwd(&root);
	path_put(&root);
}

/*
 * Linux validate_nsset() and commit_nsset(): the caller joins the @n
 * namespaces of @targets at once, or none of them. It takes CAP_SYS_ADMIN over
 * each, and over the user namespace it will be in.
 */
static int setns_install(process_t *cur, struct ns_common *const *targets,
			 size_t n)
{
	struct user_namespace *user_ns = NULL;
	struct nsproxy *ns;
	int mnt = 0;
	size_t i;
	int ret = 0;

	for (i = 0; i < n; i++)
	{
		mnt |= targets[i]->ops->type == CLONE_NEWNS;
		if (targets[i]->ops->type == CLONE_NEWUSER)
			user_ns = ns_container(targets[i], struct user_namespace);
	}
	if (user_ns)
		ret = setns_user_check(cur, user_ns);
	if (ret == 0 && mnt)
		ret = user_ns ? 0 : setns_mnt_check(cur);
	for (i = 0; ret == 0 && i < n; i++)
	{
		if (targets[i]->ops->type != CLONE_NEWUSER &&
		    (!ns_capable(targets[i]->user_ns, CAP_SYS_ADMIN) ||
		     !ns_capable(user_ns ? user_ns : current_user_ns(),
				 CAP_SYS_ADMIN)))
			ret = -EPERM;
	}
	if (ret == 0)
		ret = create_new_namespaces(0, current_nsproxy(),
					    current_user_ns(), cur->fs, &ns);
	for (i = 0; ret == 0 && i < n; i++)
	{
		if (!targets[i]->ops->install)
			continue;
		ret = targets[i]->ops->install(ns, targets[i]);
		if (ret != 0)
			put_nsproxy(ns);
	}
	if (ret != 0)
		return ret;
	if (user_ns)
		set_task_user_ns(cur, get_user_ns(user_ns));
	switch_task_namespaces(cur, ns);
	if (mnt)
		setns_mnt_root();
	return 0;
}

/*
 * The namespaces of @task of the kinds in @flags, referenced, into
 * @targets in Linux's order: their count, -EINVAL for no kind or one IR0
 * has not (Linux check_setns_flags()), -ESRCH once @task exited.
 */
static int setns_task_targets(process_t *task, unsigned long flags,
			      struct ns_common **targets)
{
	const struct proc_ns_operations *ops;
	size_t i;
	int n = 0;

	if (!flags || (flags & ~(NS_CLONE_FLAGS | CLONE_NEWUSER)))
		return -EINVAL;
	for (i = 0; (ops = ns_entry_at(i)); i++)
	{
		/* A task's pid namespace is the one its own number is in. */
		if (!(flags & ops->type) || ops == &pidns_for_children_operations)
			continue;
		targets[n] = ops->get(task);
		if (!targets[n])
		{
			while (n--)
				targets[n]->ops->put(targets[n]);
			return -ESRCH;
		}
		n++;
	}
	return n;
}

/*
 * setns(2) (Linux sys_setns()): the caller joins the namespace @fd is open
 * on, which must be of kind @nstype when that is not 0, or those of the
 * kinds in @nstype of the task the pidfd @fd names. A pid namespace is the
 * one of its next children.
 */
int64_t sys_setns(int fd, int nstype)
{
	struct ns_common *targets[NS_ENTRIES];
	process_t *cur = process_get_current();
	struct file *f __free(fput) = NULL;
	process_t *task;
	int n;
	int ret;

	if (!cur)
		return -ESRCH;
	f = fget(fd);
	if (!f)
		return -EBADF;
	targets[0] = ns_of_file(f);
	if (targets[0])
	{
		if (nstype && (unsigned long)nstype != targets[0]->ops->type)
			return -EINVAL;
		return setns_install(cur, targets, 1);
	}
	task = pidfd_task(f, NULL);
	if (!task)
		return -EINVAL;
	n = setns_task_targets(task, (unsigned long)(unsigned int)nstype,
			       targets);
	if (n < 0)
		return n;
	ret = setns_install(cur, targets, (size_t)n);
	while (n--)
		targets[n]->ops->put(targets[n]);
	return ret;
}

/*
 * unshare(2) (Linux ksys_unshare()): the caller stops sharing what @flags
 * names with the tasks it shares it with now. A new namespace needs
 * CAP_SYS_ADMIN, unless it comes with a new user namespace; for CLONE_THREAD, CLONE_SIGHAND and CLONE_VM there must
 * be nothing to unshare.
 */
int64_t sys_unshare(unsigned long flags)
{
	process_t *cur = process_get_current();
	struct user_namespace *user_ns = NULL;
	struct nsproxy *ns = NULL;
	int ret;

	if (!cur)
		return -ESRCH;
	if (flags & ~UNSHARE_VALID_FLAGS)
		return -EINVAL;
	/* Linux ksys_unshare(): what each flag brings along. */
	if (flags & CLONE_NEWUSER)
		flags |= CLONE_THREAD | CLONE_FS;
	if (flags & CLONE_VM)
		flags |= CLONE_SIGHAND;
	if (flags & CLONE_SIGHAND)
		flags |= CLONE_THREAD;
	if (flags & CLONE_NEWNS)
		flags |= CLONE_FS;
	/* The undo list stays with the namespace left. */
	if (flags & CLONE_NEWIPC)
		flags |= CLONE_SYSVSEM;
	ret = process_unshare_check(cur, flags);
	if (ret == 0 && (flags & NS_ALL_FLAGS))
		ret = clone_ns_flags_check(flags & ~(CLONE_FS | CLONE_THREAD |
						 CLONE_SYSVSEM));
	if (ret != 0)
		return ret;
	/*
	 * A private fs_struct first: a new mount namespace moves its root and
	 * cwd to the copies of their mounts. Unsharing it early is harmless,
	 * as in Linux, where only the switch to new namespaces is atomic.
	 */
	if (flags & CLONE_FS)
		ret = unshare_fs(cur);
	if (ret == 0 && (flags & CLONE_FILES))
		ret = unshare_files(cur);
	if (ret == 0 && (flags & CLONE_NEWUSER))
		ret = create_user_ns(&user_ns);
	if (ret == 0 && (flags & NS_CLONE_FLAGS))
		ret = create_new_namespaces(flags, current_nsproxy(),
					    user_ns ? user_ns : current_user_ns(),
					    cur->fs, &ns);
	if (ret != 0)
	{
		put_user_ns(user_ns);
		return ret;
	}
	if (user_ns)
		set_task_user_ns(cur, user_ns);
	/* Linux: CLONE_SYSVSEM is what exit(2) does to the undo list. */
	if (flags & CLONE_SYSVSEM)
		exit_sem(cur);
	if (ns)
		switch_task_namespaces(cur, ns);
	return 0;
}
