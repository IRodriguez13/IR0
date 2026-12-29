/* SPDX-License-Identifier: GPL-3.0-only */
/**
 * IR0 Kernel — Core system software
 * Copyright (C) 2026  Iván Rodriguez
 *
 * This file is part of the IR0 Operating System.
 * Distributed under the terms of the GNU General Public License v3.0.
 * See the LICENSE file in the project root for full license information.
 *
 * File: ipc_namespace.h
 * Description: IPC namespaces (Linux ipc/namespace.c): the System V
 *              message queues, semaphore sets and shared memory segments
 *              a task reaches are those of its namespace.
 */

#ifndef _IR0_IPC_NAMESPACE_H
#define _IR0_IPC_NAMESPACE_H

struct user_namespace;
struct ipc_namespace;

extern struct ipc_namespace init_ipc_ns;
extern const struct proc_ns_operations ipcns_operations;

/*
 * Linux copy_ipcs(): *@out is @old with one more reference, or with
 * CLONE_NEWIPC in @flags a new empty namespace. 0, -ENOMEM or -ENOSPC.
 */
int copy_ipcs(unsigned long flags, struct user_namespace *user_ns,
		struct ipc_namespace *old,
	      struct ipc_namespace **out);
void get_ipc_ns(struct ipc_namespace *ns);
/* The last reference removes every object left in @ns. */
void put_ipc_ns(struct ipc_namespace *ns);

#endif /* _IR0_IPC_NAMESPACE_H */
