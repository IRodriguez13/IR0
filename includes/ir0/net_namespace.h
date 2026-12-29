/* SPDX-License-Identifier: GPL-3.0-only */
/**
 * IR0 Kernel — Core system software
 * Copyright (C) 2026  Iván Rodriguez
 *
 * File: net_namespace.h
 * Description: Network namespaces (Linux net/core/net_namespace.c): the
 *              interfaces, addresses, routes, ports and abstract AF_UNIX
 *              names a task reaches are those of its namespace.
 */

#pragma once

#include <ir0/nsproxy.h>
#include <ir0/refcount.h>

struct net_device;

struct user_namespace;
struct net
{
	refcount_t count;
	struct ns_common ns;
	/*
	 * Its devices, newest first. They change under rtnl_lock() and
	 * dev_base_lock (net/dev.c); either is enough to walk them.
	 */
	struct net_device *dev_base;
	int last_ifindex;
	/* lo, which lives as long as the namespace. */
	struct net_device *loopback_dev;
	/* What the inet stack keeps for it (net/netns.rs). */
	void *inet;
	struct net *cleanup_next;	/* once its last reference is gone */
};

extern struct net init_net;
extern const struct proc_ns_operations netns_operations;

/*
 * Linux copy_net_ns(): *@out is @old with one more reference, or with
 * CLONE_NEWNET in @flags a new namespace that holds only lo, down. 0,
 * -ENOMEM or -ENOSPC.
 */
int copy_net_ns(unsigned long flags, struct user_namespace *user_ns,
		struct net *old, struct net **out);
void get_net(struct net *net);
/* @net with one more reference, or NULL when its last one is gone. */
struct net *maybe_get_net(struct net *net);
/*
 * The last reference has the net_rx thread take the namespace down
 * (cleanup_net()): any context, any lock but a leaf.
 */
void put_net(struct net *net);
/* The caller's namespace. */
struct net *current_net(void);
/* Has the caller @cap over the user namespace of @net (Linux sk_net_capable())? */
bool net_capable(const struct net *net, int cap);
/* @task's, referenced, or NULL once it left its namespaces. */
struct net *task_get_net(struct process *task);

/*
 * The namespace of the task the caller calls @pid, and of the /proc/<pid>/ns/net
 * open as @fd, with a reference: 0, -ESRCH, -EBADF or -EINVAL.
 */
int get_net_ns_by_pid(int pid, struct net **out);
int get_net_ns_by_fd(int fd, struct net **out);

/* The number @net knows @peer by (IFLA_LINK_NETNSID), given now if need be. */
int peernet2id(struct net *net, struct net *peer);
/* The namespaces without references go, their devices with them. */
void cleanup_net(void);
