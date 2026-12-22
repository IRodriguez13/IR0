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

#include <linux/ipc.h>
#include <stdint.h>

/* The permission bits of ipc64_perm.mode; the rest is the type's. */
#define IPC_PERM_MASK	0777

/* ipc_sleep(): the status of a waiter until a waker gives it a result. */
#define IPC_SLEEPING	1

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
};

/* The objects of one type by slot (Linux struct ipc_ids). */
struct ipc_ids
{
	struct ipc_object *objects;
	int generation;
	int max; /* SHMMNI, SEMMNI or MSGMNI */
};

#define IPC_IDS_INIT(n) { .objects = NULL, .generation = 0, .max = (n) }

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

void ipc_remove(struct ipc_ids *ids, struct ipc_object *obj);

/* IPC_SET: the owner and the permission bits of @in. */
void ipc_set_perm(struct ipc_object *obj, const struct ipc64_perm *in);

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
