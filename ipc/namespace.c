/* SPDX-License-Identifier: GPL-3.0-only */
/**
 * IR0 Kernel — Core system software
 * Copyright (C) 2026  Iván Rodriguez
 *
 * File: namespace.c
 * Description: IPC namespaces: the objects of each System V type, one set
 *              per namespace (Linux ipc/namespace.c).
 */

#include <ir0/ipc_namespace.h>
#include "util.h"
#include <ir0/errno.h>
#include <ir0/kmem.h>
#include <ir0/process.h>
#include <ir0/sysv_sem.h>
#include <ir0/user_namespace.h>
#include <linux/msg.h>
#include <linux/sem.h>
#include <linux/shm.h>

#define IPC_NS_IDS_INIT                                                    \
	{                                                                  \
		[IPC_SEM_IDS] = IPC_IDS_INIT(SEMMNI),                      \
		[IPC_MSG_IDS] = IPC_IDS_INIT(MSGMNI),                      \
		[IPC_SHM_IDS] = IPC_IDS_INIT(SHMMNI),                      \
	}

struct ipc_namespace init_ipc_ns = {
	.count = { ATOMIC_INIT(1) },
	.ns = { .inum = PROC_IPC_INIT_INO, .ops = &ipcns_operations,
	        .user_ns = &init_user_ns },
	.ids = IPC_NS_IDS_INIT,
	.mq = { .limits = MQ_LIMITS_INIT },
};

static const struct ipc_ids ipc_ids_init[IPC_KINDS] = IPC_NS_IDS_INIT;

struct ipc_namespace *current_ipc_ns(void)
{
	return current_nsproxy()->ipc_ns;
}

struct ipc_ids *current_ipc_ids(enum ipc_kind kind)
{
	return &current_ipc_ns()->ids[kind];
}

void get_ipc_ns(struct ipc_namespace *ns)
{
	refcount_inc(&ns->count);
}

/* Linux free_ipc_ns(): what no task can reach any more goes. */
void put_ipc_ns(struct ipc_namespace *ns)
{
	if (!ns || !refcount_dec_and_test(&ns->count))
		return;
	sem_exit_ns(ns);
	msg_exit_ns(ns);
	shm_exit_ns(ns);
	mq_exit_ns(ns);
	ns_common_free(&ns->ns);
	kfree(ns);
}

int copy_ipcs(unsigned long flags, struct user_namespace *user_ns,
		struct ipc_namespace *old,
	      struct ipc_namespace **out)
{
	struct ipc_namespace *ns;
	int ret;
	int i;

	if (!(flags & CLONE_NEWIPC))
	{
		get_ipc_ns(old);
		*out = old;
		return 0;
	}
	ns = kcalloc(1, sizeof(*ns));
	if (!ns)
		return -ENOMEM;
	ret = ns_common_init(&ns->ns, &ipcns_operations, user_ns);
	if (ret != 0)
	{
		kfree(ns);
		return ret;
	}
	refcount_set(&ns->count, 1);
	for (i = 0; i < IPC_KINDS; i++)
		ns->ids[i] = ipc_ids_init[i];
	mq_init_ns(ns);
	*out = ns;
	return 0;
}

static struct ns_common *ipcns_get(struct process *task)
{
	struct nsproxy *nsproxy = task_get_nsproxy(task);
	struct ipc_namespace *ns;

	if (!nsproxy)
		return NULL;
	ns = nsproxy->ipc_ns;
	get_ipc_ns(ns);
	put_nsproxy(nsproxy);
	return &ns->ns;
}

static void ipcns_put(struct ns_common *ns)
{
	put_ipc_ns(ns_container(ns, struct ipc_namespace));
}

/* Linux ipcns_install(): the undo list stays with the namespace left. */
static int ipcns_install(struct nsproxy *nsproxy, struct ns_common *new)
{
	struct ipc_namespace *ns = ns_container(new, struct ipc_namespace);

	exit_sem(process_get_current());
	get_ipc_ns(ns);
	put_ipc_ns(nsproxy->ipc_ns);
	nsproxy->ipc_ns = ns;
	return 0;
}

const struct proc_ns_operations ipcns_operations = {
	.name = "ipc",
	.type = CLONE_NEWIPC,
	.get = ipcns_get,
	.put = ipcns_put,
	.install = ipcns_install,
};
