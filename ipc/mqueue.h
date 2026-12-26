/* SPDX-License-Identifier: GPL-3.0-only */
/**
 * IR0 Kernel — Core system software
 * Copyright (C) 2026  Iván Rodriguez
 *
 * File: mqueue.h
 * Description: What the mqueue filesystem (ipc/mqueue_fs.c) asks of the
 *              POSIX message queues of a namespace (ipc/mqueue.c): each
 *              queue is a file named after it in the root directory.
 */

#pragma once

#include <ir0/stat.h>
#include <ir0/types.h>
#include <stddef.h>

struct ipc_namespace;

/* The root (@name "") or the queue @name: 0, -ENOENT. */
int mq_ns_stat(struct ipc_namespace *ns, const char *name, stat_t *st);
/*
 * @emit for each queue of @ns, under the lock: it returns nonzero to stop.
 * The number emitted.
 */
int mq_ns_list(struct ipc_namespace *ns,
	       int (*emit)(void *ctx, const char *name), void *ctx);
/* A queue with the default limits, as open(O_CREAT) makes it: 0 or -errno. */
int mq_ns_create(struct ipc_namespace *ns, const char *name, mode_t mode);
/* mq_unlink(3) of @name: 0 or -errno. */
int mq_ns_unlink(struct ipc_namespace *ns, const char *name);
/* The status line read(2) shows, from @offset: 0 or -errno. */
int mq_ns_read(struct ipc_namespace *ns, const char *name, void *buf,
	       size_t count, size_t *done, off_t offset);
/* chmod(2) and chown(2), ((uid_t)-1 keeps one): 0 or -errno. */
int mq_ns_chmod(struct ipc_namespace *ns, const char *name, mode_t mode);
int mq_ns_chown(struct ipc_namespace *ns, const char *name, uid_t uid,
		gid_t gid);
