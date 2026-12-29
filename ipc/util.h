/* SPDX-License-Identifier: GPL-3.0-only */
/**
 * IR0 Kernel — Core system software
 * Copyright (C) 2026  Iván Rodriguez
 *
 * File: util.h
 * Description: What System V shared memory, semaphores and message queues
 *              share: ids, keys, owners and permissions (Linux ipc/util.c).
 */

#pragma once

#include <ir0/ipc_namespace.h>
#include <ir0/mqueue.h>
#include <ir0/nsproxy.h>
#include <linux/ipc.h>
#include <stddef.h>
#include <stdint.h>

/* The permission bits of ipc64_perm.mode; the rest is the type's. */
#define IPC_PERM_MASK	0777

/* ipc_sleep(): the status of a waiter until a waker gives it a result. */
#define IPC_SLEEPING	1

/* Linux DFLT_QUEUESMAX, DFLT_MSGMAX, DFLT_MSGSIZEMAX and the defaults. */
#define MQ_LIMITS_INIT                                                     \
	{                                                                  \
		[MQ_QUEUES_MAX] = 256, [MQ_MSG_MAX] = 10,                  \
		[MQ_MSGSIZE_MAX] = 8192, [MQ_MSG_DEFAULT] = 10,            \
		[MQ_MSGSIZE_DEFAULT] = 8192,                               \
	}

/* What an operation asks of ipc_permission(), in the bits of the mode. */
#define IPC_WANT_READ	0444
#define IPC_WANT_WRITE	0222

/*
 * One object of a type: the first member of the type's own struct. The
 * caller holds the lock of its ipc_ids for every function here.
 */
struct ipc_object
{
	struct ipc64_perm perm;
	int id;
	struct ipc_object *next;
	struct ipc_ids *ids; /* where ipc_add() put it */
};

struct msqid64_ds;
struct semid64_ds;
struct shmid64_ds;
struct shm_info;
struct shminfo64;

/*
 * The structures of the *ctl calls between the kernel and a program of either
 * ABI, 0 or -EFAULT (ipc/compat.c). Of one that comes in, only what IPC_SET
 * changes is sure to be there.
 */
int copy_semid_to_user(void *buf, const struct semid64_ds *ds);
int copy_semid_from_user(struct semid64_ds *ds, const void *buf);
int copy_msqid_to_user(void *buf, const struct msqid64_ds *ds);
int copy_msqid_from_user(struct msqid64_ds *ds, const void *buf);
int copy_shmid_to_user(void *buf, const struct shmid64_ds *ds);
int copy_shmid_from_user(struct shmid64_ds *ds, const void *buf);
int copy_shminfo_to_user(void *buf, const struct shminfo64 *info);
int copy_shm_usage_to_user(void *buf, const struct shm_info *info);

/* The objects of one type by slot (Linux struct ipc_ids). */
struct ipc_ids
{
	struct ipc_object *objects;
	int generation;
	int max; /* SHMMNI, SEMMNI or MSGMNI */
	size_t units; /* the semaphores, or the messages, of all objects */
	size_t bytes; /* the text of those messages */
};

#define IPC_IDS_INIT(n) { .objects = NULL, .generation = 0, .max = (n) }

/* The types, each one ipc_ids of a namespace (Linux ipc_namespace.ids[]). */
enum ipc_kind
{
	IPC_SEM_IDS,
	IPC_MSG_IDS,
	IPC_SHM_IDS,
	IPC_KINDS,
};

struct mqueue;

/*
 * The POSIX message queues of a namespace and its /proc/sys/fs/mqueue
 * limits (Linux mq_* of struct ipc_namespace), under the lock of
 * ipc/mqueue.c. A queue counts until it is gone, also unlinked and open.
 */
struct mq_ns
{
	struct mqueue *queues; /* by name */
	unsigned long queues_count;
	unsigned long limits[MQ_SYSCTLS];
};

/*
 * Linux struct ipc_namespace: the objects of each type. The lock of each
 * type guards its ipc_ids in every namespace. A task reaches only those
 * of its own; an attached shared memory segment keeps its namespace.
 */
struct ipc_namespace
{
	refcount_t count;
	struct ns_common ns;
	struct ipc_ids ids[IPC_KINDS];
	struct mq_ns mq;
};

/* The limits of a new namespace (Linux mq_init_ns()). */
void mq_init_ns(struct ipc_namespace *ns);

/* The caller's namespace, and its objects of type @kind. */
struct ipc_namespace *current_ipc_ns(void);
struct ipc_ids *current_ipc_ids(enum ipc_kind kind);

/*
 * When a namespace goes, each type removes what is left of its own
 * (Linux msg_exit_ns(), sem_exit_ns(), shm_exit_ns()).
 */
void msg_exit_ns(struct ipc_namespace *ns);
void sem_exit_ns(struct ipc_namespace *ns);
void shm_exit_ns(struct ipc_namespace *ns);
void mq_exit_ns(struct ipc_namespace *ns);

int ipc_slot(const struct ipc_object *obj);

/* The object @id names, or with @by_slot the one in slot @id. */
struct ipc_object *ipc_find(const struct ipc_ids *ids, int id, int by_slot);

/* The object of @key, not IPC_PRIVATE. */
struct ipc_object *ipc_find_key(const struct ipc_ids *ids, int key);

/* Linux ipcperms(): @want in the bits of the mode (0444, 0222, or a flag). */
int ipc_permission(const struct ipc_object *obj, unsigned int want);

/* Linux ipcctl_obtain_check(): the caller may change or remove @obj. */
int ipc_owner(const struct ipc_object *obj);

/*
 * Linux ipc_addid(): gives @obj the lowest free slot and a new id, with
 * the caller as owner and creator and the permissions of @flg. Returns
 * the id, or -ENOSPC.
 */
int ipc_add(struct ipc_ids *ids, struct ipc_object *obj, int key, int flg);

void ipc_remove(struct ipc_object *obj);

/*
 * IPC_SET: the owner and the permission bits of @in, or -EINVAL when the
 * caller's user namespace has no such owner.
 */
int ipc_set_perm(struct ipc_object *obj, const struct ipc64_perm *in);

/* The permissions of @obj as the caller's user namespace sees them. */
struct ipc64_perm ipc_perm_user(const struct ipc_object *obj);

/* The highest slot in use, what IPC_INFO and *_INFO return; 0 if none. */
int ipc_last_slot(const struct ipc_ids *ids);

/*
 * Sleep until a waker sets *@status to a result (0 or -errno) and wakes the
 * task, until @deadline_ns (monotonic) if @timed, or a signal. Called
 * without the lock. Returns 0 when woken, -EAGAIN at the deadline, -EINTR
 * for a signal; the caller takes the lock again, and a result already in
 * *@status wins over the timeout or the signal.
 */
int ipc_sleep(const volatile int *status, int timed, uint64_t deadline_ns);
