/* SPDX-License-Identifier: GPL-3.0-only */
/**
 * IR0 Kernel — Core system software
 * Copyright (C) 2026  Iván Rodriguez
 *
 * File: net_namespace.c
 * Description: Network namespaces, after Linux net/core/net_namespace.c.
 *
 * A task (through its nsproxy), a socket, a TCP connection that outlives
 * its socket and an open nsfs file each hold a reference. The last one may
 * go in any context, so the net_rx thread takes the namespace down: its
 * hardware devices go back to init_net, the others with it.
 */

#include <ir0/net_namespace.h>
#include <ir0/errno.h>
#include <ir0/if_link.h>
#include <ir0/kmem.h>
#include <ir0/net.h>
#include <ir0/netdevice.h>
#include <ir0/process.h>
#include <ir0/rtnetlink.h>
#include <ir0/spinlock.h>
#include <ir0/user_namespace.h>
#include "net_internal.h"

struct net init_net = {
	.count = { ATOMIC_INIT(1) },
	.ns = { .inum = PROC_NET_INIT_INO, .ops = &netns_operations,
	        .user_ns = &init_user_ns },
};

/* Namespaces whose last reference is gone. A leaf. */
static ir0_spinlock_t cleanup_lock = IR0_SPINLOCK_INIT(IR0_LOCK_SUBSYS_LEAF);
static struct net *cleanup_list;

void get_net(struct net *net)
{
	refcount_inc(&net->count);
}

struct net *maybe_get_net(struct net *net)
{
	return net && refcount_inc_not_zero(&net->count) ? net : NULL;
}

void put_net(struct net *net)
{
	unsigned long flags;

	if (!net || !refcount_dec_and_test(&net->count))
		return;
	flags = ir0_spin_lock_irqsave(&cleanup_lock);
	net->cleanup_next = cleanup_list;
	cleanup_list = net;
	ir0_spin_unlock_irqrestore(&cleanup_lock, flags);
	net_rx_kick();
}

struct net *current_net(void)
{
	return current_nsproxy()->net_ns;
}

bool net_capable(const struct net *net, int cap)
{
	return ns_capable(net->ns.user_ns, cap);
}

struct net *task_get_net(struct process *task)
{
	struct nsproxy *nsproxy = task_get_nsproxy(task);
	struct net *net;

	if (!nsproxy)
		return NULL;
	net = nsproxy->net_ns;
	get_net(net);
	put_nsproxy(nsproxy);
	return net;
}

int get_net_ns_by_pid(int pid, struct net **out)
{
	struct process *task __free(put_task) = find_get_task_by_vpid(pid);
	struct net *net;

	if (!task)
		return -ESRCH;
	net = task_get_net(task);
	if (!net)
		return -ESRCH;
	*out = net;
	return 0;
}

int get_net_ns_by_fd(int fd, struct net **out)
{
	struct file *f __free(fput) = fget(fd);
	struct ns_common *ns;

	if (!f)
		return -EBADF;
	ns = ns_of_file(f);
	if (!ns || ns->ops != &netns_operations)
		return -EINVAL;
	*out = ns_container(ns, struct net);
	get_net(*out);
	return 0;
}

/* A device of @net other than lo, or NULL. rtnl held. */
static struct net_device *net_other_device(const struct net *net)
{
	struct net_device *dev = net->dev_base;

	return dev == net->loopback_dev && dev ? dev->next : dev;
}

/*
 * The devices of @net leave it, lo last: a virtual one ends, and may take
 * another with it; hardware goes back to init_net. rtnl held.
 */
static void net_exit_devices(struct net *net)
{
	struct net_device *dev;

	while ((dev = net_other_device(net)))
	{
		if (rtnl_dellink(dev) == -EOPNOTSUPP &&
		    dev_change_net_namespace(dev, &init_net, "dev%d") != 0)
			unregister_netdevice(dev);
	}
	loopback_net_exit(net);
}

/* A namespace nobody holds any more. */
static void net_free(struct net *net)
{
	rtnl_lock();
	net_exit_devices(net);
	inet_net_exit(net);
	rtnl_unlock();
	ns_common_free(&net->ns);
	kfree(net);
}

void cleanup_net(void)
{
	unsigned long flags;
	struct net *gone;

	flags = ir0_spin_lock_irqsave(&cleanup_lock);
	gone = cleanup_list;
	cleanup_list = NULL;
	ir0_spin_unlock_irqrestore(&cleanup_lock, flags);
	while (gone)
	{
		struct net *next = gone->cleanup_next;

		net_free(gone);
		gone = next;
	}
}

/* Linux setup_net(): the inet state, then lo. */
static int setup_net(struct net *net, struct user_namespace *user_ns)
{
	int ret = ns_common_init(&net->ns, &netns_operations, user_ns);

	if (ret != 0)
		return ret;
	ret = inet_net_init(net);
	if (ret != 0)
	{
		ns_common_free(&net->ns);
		return ret;
	}
	rtnl_lock();
	ret = loopback_net_init(net);
	if (ret != 0)
		inet_net_exit(net);
	rtnl_unlock();
	if (ret != 0)
		ns_common_free(&net->ns);
	return ret;
}

int copy_net_ns(unsigned long flags, struct user_namespace *user_ns,
		struct net *old, struct net **out)
{
	struct net *net;
	int ret;

	if (!(flags & CLONE_NEWNET))
	{
		get_net(old);
		*out = old;
		return 0;
	}
	net = kcalloc(1, sizeof(*net));
	if (!net)
		return -ENOMEM;
	refcount_set(&net->count, 1);
	ret = setup_net(net, user_ns);
	if (ret != 0)
	{
		kfree(net);
		return ret;
	}
	*out = net;
	return 0;
}

static struct ns_common *netns_get(struct process *task)
{
	struct net *net = task_get_net(task);

	return net ? &net->ns : NULL;
}

static void netns_put(struct ns_common *ns)
{
	put_net(ns_container(ns, struct net));
}

static int netns_install(struct nsproxy *nsproxy, struct ns_common *new)
{
	struct net *net = ns_container(new, struct net);

	get_net(net);
	put_net(nsproxy->net_ns);
	nsproxy->net_ns = net;
	return 0;
}

const struct proc_ns_operations netns_operations = {
	.name = "net",
	.type = CLONE_NEWNET,
	.get = netns_get,
	.put = netns_put,
	.install = netns_install,
};
