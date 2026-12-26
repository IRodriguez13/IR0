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
#include <ir0/files_struct.h>
#include <ir0/fs_struct.h>
#include <ir0/kmem.h>
#include <ir0/mnt_namespace.h>
#include <ir0/pid_namespace.h>
#include <ir0/process.h>
#include <ir0/process_domains.h>
#include <ir0/spinlock.h>
#include <ir0/sysv_sem.h>
#include <ir0/utsname.h>
#include "nsproxy_syscalls.h"

/* Every CLONE_NEW* flag Linux knows, IR0's or not. */
#define NS_ALL_FLAGS                                                       \
	(CLONE_NEWNS | CLONE_NEWCGROUP | CLONE_NEWUTS | CLONE_NEWIPC |     \
	 CLONE_NEWUSER | CLONE_NEWPID | CLONE_NEWNET | CLONE_NEWTIME)
/* The flags unshare(2) takes (Linux check_unshare_flags()). */
#define UNSHARE_VALID_FLAGS                                                \
	(CLONE_THREAD | CLONE_FS | CLONE_SIGHAND | CLONE_VM | CLONE_FILES |  \
	 CLONE_SYSVSEM | NS_ALL_FLAGS)

struct nsproxy init_nsproxy = {
	.count = { ATOMIC_INIT(1) },
	.uts_ns = &init_uts_ns,
	.mnt_ns = &init_mnt_ns,
	.pid_ns_for_children = &init_pid_ns,
};

static ir0_spinlock_t ns_inum_lock = IR0_SPINLOCK_INIT(IR0_LOCK_SUBSYS);
/* PROC_MNT_INIT_INO is init_mnt_ns's. */
static unsigned int ns_next_inum = PROC_MNT_INIT_INO + 1;

int ns_alloc_inum(struct ns_common *ns)
{
	unsigned long flags = ir0_spin_lock_irqsave(&ns_inum_lock);
	int ret = 0;

	/* Past 0xFFFFFFFF the counter is 0 again: no number is left. */
	if (ns_next_inum < PROC_DYNAMIC_FIRST)
		ret = -ENOSPC;
	else
		ns->inum = ns_next_inum++;
	ir0_spin_unlock_irqrestore(&ns_inum_lock, flags);
	return ret;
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
	if (ns->mnt_ns)
		put_mnt_ns(ns->mnt_ns);
	put_pid_ns(ns->pid_ns_for_children);
	kfree(ns);
}

void put_nsproxy(struct nsproxy *ns)
{
	if (ns && refcount_dec_and_test(&ns->count))
		free_nsproxy(ns);
}

/*
 * Linux create_new_namespaces(): a new nsproxy with @old's namespaces, a
 * new one of each kind in @flags. @new_fs is the fs_struct of the task
 * that will use it, for a new mount namespace.
 */
static int create_new_namespaces(unsigned long flags, struct nsproxy *old,
				 struct fs_struct *new_fs,
				 struct nsproxy **out)
{
	struct nsproxy *ns = kcalloc(1, sizeof(*ns));
	int ret;

	if (!ns)
		return -ENOMEM;
	refcount_set(&ns->count, 1);
	ret = copy_utsname(flags, old->uts_ns, &ns->uts_ns);
	if (ret == 0)
		ret = copy_mnt_ns(flags, old->mnt_ns, new_fs, &ns->mnt_ns);
	if (ret == 0)
		ret = copy_pid_ns(flags,
				  task_active_pid_ns(process_get_current()),
				  old->pid_ns_for_children,
				  &ns->pid_ns_for_children);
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
	if (flags & CLONE_NEWUSER)
		return -EINVAL;
	/* Linux copy_process(): a new mount table needs a root of its own. */
	if ((flags & (CLONE_NEWNS | CLONE_FS)) == (CLONE_NEWNS | CLONE_FS))
		return -EINVAL;
	/*
	 * A thread is in its group's pid namespace: not in a new one, nor
	 * while the caller's children go to another (unshare, setns).
	 */
	if ((flags & CLONE_THREAD) &&
	    ((flags & CLONE_NEWPID) ||
	     current_nsproxy()->pid_ns_for_children !=
		     task_active_pid_ns(process_get_current())))
		return -EINVAL;
	if (!(flags & NS_ALL_FLAGS))
		return 0;
	if (!capable(CAP_SYS_ADMIN))
		return -EPERM;
	/* Linux without CONFIG_<kind>_NS: the kinds IR0 has not are EINVAL. */
	if (flags & NS_ALL_FLAGS & ~NS_CLONE_FLAGS)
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
	ret = create_new_namespaces(flags, old, child->fs, &ns);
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

/*
 * unshare(2) (Linux ksys_unshare()): the caller stops sharing what @flags
 * names with the tasks it shares it with now. A new namespace needs
 * CAP_SYS_ADMIN; for CLONE_THREAD, CLONE_SIGHAND and CLONE_VM there must
 * be nothing to unshare.
 */
int64_t sys_unshare(unsigned long flags)
{
	process_t *cur = process_get_current();
	struct nsproxy *ns = NULL;
	int ret;

	if (!cur)
		return -ESRCH;
	if (flags & ~UNSHARE_VALID_FLAGS)
		return -EINVAL;
	/* Linux ksys_unshare(): what each flag brings along. */
	if (flags & CLONE_VM)
		flags |= CLONE_SIGHAND;
	if (flags & CLONE_SIGHAND)
		flags |= CLONE_THREAD;
	if (flags & CLONE_NEWNS)
		flags |= CLONE_FS;
	ret = process_unshare_check(cur, flags);
	if (ret == 0 && (flags & NS_ALL_FLAGS))
		ret = clone_ns_flags_check(flags & ~(CLONE_FS | CLONE_THREAD));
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
	if (ret == 0 && (flags & NS_ALL_FLAGS))
		ret = create_new_namespaces(flags, current_nsproxy(), cur->fs,
					    &ns);
	if (ret != 0)
		return ret;
	/* Linux: CLONE_SYSVSEM is what exit(2) does to the undo list. */
	if (flags & CLONE_SYSVSEM)
		exit_sem(cur);
	if (ns)
		switch_task_namespaces(cur, ns);
	return 0;
}
