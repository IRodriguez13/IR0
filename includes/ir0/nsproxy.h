/* SPDX-License-Identifier: GPL-3.0-only */
/**
 * IR0 Kernel — Core system software
 * Copyright (C) 2026  Iván Rodriguez
 *
 * This file is part of the IR0 Operating System.
 * Distributed under the terms of the GNU General Public License v3.0.
 * See the LICENSE file in the project root for full license information.
 *
 * File: nsproxy.h
 * Description: Linux namespaces: the struct nsproxy every task points to,
 *              the refcounted namespaces it holds, and what clone(2),
 *              unshare(2) and setns(2) do with them (kernel/nsproxy/).
 */

#ifndef _IR0_NSPROXY_H
#define _IR0_NSPROXY_H

#include <ir0/clone.h>
#include <ir0/refcount.h>
#include <ir0/stat.h>
#include <stddef.h>
#include <stdint.h>

/*
 * The namespaces IR0 makes new and a struct nsproxy holds. The user namespace
 * (CLONE_NEWUSER) is with the credentials (<ir0/user_namespace.h>).
 */
#define NS_CLONE_FLAGS \
	(CLONE_NEWUTS | CLONE_NEWIPC | CLONE_NEWNS | CLONE_NEWPID | \
	 CLONE_NEWNET)

struct inode;

/* Linux include/linux/proc_ns.h: the inode numbers of the first namespaces. */
#define PROC_IPC_INIT_INO 0xEFFFFFFFU
#define PROC_UTS_INIT_INO 0xEFFFFFFEU
#define PROC_USER_INIT_INO 0xEFFFFFFDU
#define PROC_PID_INIT_INO 0xEFFFFFFCU
/* The others come from here on, one per namespace (PROC_DYNAMIC_FIRST). */
#define PROC_DYNAMIC_FIRST 0xF0000000U
/* The first of them, which Linux's boot gives the initial mount namespace. */
#define PROC_MNT_INIT_INO PROC_DYNAMIC_FIRST
/* The second one is the initial network namespace's. */
#define PROC_NET_INIT_INO (PROC_DYNAMIC_FIRST + 1U)

struct fs_struct;
struct ipc_namespace;
struct mnt_namespace;
struct net;
struct pid_namespace;
struct process;
struct file;
struct nsproxy;
struct user_namespace;
struct uts_namespace;

/*
 * Linux struct ns_common: what a namespace shows in /proc/<pid>/ns and
 * what setns(2) joins.
 */
struct ns_common
{
	unsigned int inum;
	const struct proc_ns_operations *ops;
	/* Capabilities over it are those over this one; referenced. */
	struct user_namespace *user_ns;
};

/* The namespace of @type around its member ns (Linux container_of()). */
#define ns_container(ptr, type) \
	((type *)((char *)(ptr) - offsetof(type, ns)))

/* Linux struct proc_ns_operations: one per kind of namespace. */
struct proc_ns_operations
{
	const char *name; /* the link's name and its "<name>:[inum]" */
	unsigned long type; /* its CLONE_NEW* flag */
	/* @task's namespace of this kind, referenced, or NULL (it exited). */
	struct ns_common *(*get)(struct process *task);
	void (*put)(struct ns_common *ns);
	/*
	 * setns(2): @ns, which the caller may join, goes into @nsproxy. NULL
	 * for a user namespace, which is not in one.
	 */
	int (*install)(struct nsproxy *nsproxy, struct ns_common *ns);
};

/*
 * Linux struct nsproxy: the namespaces a task is in, shared by the tasks
 * that are in the same ones. Each member holds a reference.
 */
struct nsproxy
{
	refcount_t count;
	struct uts_namespace *uts_ns;
	struct ipc_namespace *ipc_ns;
	struct mnt_namespace *mnt_ns;
	/* Where its children's pids come from (CLONE_NEWPID, setns). */
	struct pid_namespace *pid_ns_for_children;
	struct net *net_ns;
};

extern struct nsproxy init_nsproxy;

/*
 * A new namespace of the kind @ops, of @user_ns (Linux ns_common_init()): 0, or
 * -ENOSPC once the 2^28 inode numbers above PROC_DYNAMIC_FIRST were all given.
 * ns_common_free() before its memory goes.
 */
int ns_common_init(struct ns_common *ns, const struct proc_ns_operations *ops,
		   struct user_namespace *user_ns);
void ns_common_free(struct ns_common *ns);

/*
 * The namespaces of @p (Linux task_lock() + p->nsproxy), referenced, or
 * NULL for a task that left them (it exited). The caller puts it.
 */
struct nsproxy *task_get_nsproxy(struct process *p);
/* The caller's own namespaces, init_nsproxy before the first task. */
struct nsproxy *current_nsproxy(void);
void put_nsproxy(struct nsproxy *ns);

/*
 * fork/clone (Linux copy_namespaces()): @child shares @parent's nsproxy,
 * or gets one with a new namespace for each CLONE_NEW* in @flags, of the
 * user namespace @child is in already. The
 * flags were checked by clone_ns_flags_check(). 0 or -ENOMEM/-ENOSPC.
 */
int copy_namespaces(unsigned long flags, struct process *child,
		    struct process *parent);
/*
 * The checks of Linux copy_namespaces() and copy_process() on the
 * namespace flags of a clone(2): 0, -EINVAL or -EPERM.
 */
int clone_ns_flags_check(unsigned long flags);
/* Linux exit_task_namespaces(): @p leaves its namespaces. Idempotent. */
void exit_task_namespaces(struct process *p);
/*
 * The links of /proc/<pid>/ns in their order (Linux ns_entries[]): the
 * @i-th kind, or NULL past the last.
 */
const struct proc_ns_operations *ns_entry_at(size_t i);

/*
 * fs/nsfs.c (Linux nsfs): the file a namespace is, which stat(2) shows
 * with the namespace's inode number and setns(2) joins.
 */
/* "<kind>:[inum]" of @task's namespace of @ops into @buf: length or -ENOENT. */
int ns_get_name(char *buf, size_t count, struct process *task,
		const struct proc_ns_operations *ops);
/* The namespace @f is the open file of, or NULL. */
struct ns_common *ns_of_file(struct file *f);
/* The namespace that the nsfs inode @inode is, or NULL for another's. */
struct ns_common *ns_of_inode(const struct inode *inode);
/* A new open file, of no descriptor, of @task's namespace of @ops: 0 or -errno. */
int ns_task_file(struct process *task, const struct proc_ns_operations *ops,
		 struct file **out);
/* A new open file of the nsfs inode @inode: an fd or -errno. */
int ns_open_inode(struct inode *inode, int flags);
/* mount(2) MS_BIND of the nsfs inode @inode on the file @target. */
int ns_bind_mount(struct inode *inode, const char *target);
/* "mnt:[4026531840]": what @ns is called, as snprintf(). */
int ns_name(char *buf, size_t count, const struct ns_common *ns);

#endif /* _IR0_NSPROXY_H */
