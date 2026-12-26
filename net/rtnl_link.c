/* SPDX-License-Identifier: GPL-3.0-only */
/**
 * IR0 Kernel — Core system software
 * Copyright (C) 2026  Iván Rodriguez
 *
 * File: rtnl_link.c
 * Description: The registry of the kinds of virtual interface, after the
 * link_ops of Linux net/core/rtnetlink.c.
 */

#include <ir0/errno.h>
#include <ir0/if_link.h>
#include <ir0/netdevice.h>
#include <ir0/rtnetlink.h>
#include <string.h>

/* Filled while the network starts, before any request; then read only. */
static struct rtnl_link_ops *link_ops;

void rtnl_link_register(struct rtnl_link_ops *ops)
{
	ops->next = link_ops;
	link_ops = ops;
}

int rtnl_newlink(const char *kind, const struct rtnl_link_conf *conf,
		 const struct rtnl_link_conf *peer)
{
	const struct rtnl_link_ops *ops;

	for (ops = link_ops; ops; ops = ops->next)
	{
		if (strcmp(ops->kind, kind) == 0)
			return ops->newlink(conf, peer);
	}
	return -EOPNOTSUPP;
}

int rtnl_dellink(struct net_device *dev)
{
	if (!dev->rtnl_link_ops)
		return -EOPNOTSUPP;
	dev->rtnl_link_ops->dellink(dev);
	return 0;
}

int rtnl_register_link(struct net_device *dev, const struct rtnl_link_conf *conf,
		       const char *pat)
{
	struct net_device *other __free(dev_put) = NULL;
	int ret;

	if (conf->ifindex)
		other = dev_get_by_index(conf->net, conf->ifindex);
	if (other)
		return -EBUSY;
	if (conf->mtu)
	{
		ret = dev_set_mtu(dev, (int)conf->mtu);
		if (ret)
			return ret;
	}
	if (conf->has_addr)
		memcpy(dev->dev_addr, conf->addr, ETH_ALEN);
	dev->name = conf->name[0] ? conf->name : pat;
	dev->net = conf->net;
	dev->ifindex = conf->ifindex;
	ret = register_netdevice(dev);
	if (ret)
		dev->net = NULL;
	return ret;
}

int rtnl_configure_link(struct net_device *dev, const struct rtnl_link_conf *conf)
{
	unsigned int flags = dev->flags;
	int ret;

	if (conf->change)
		flags = (flags & ~conf->change) | (conf->flags & conf->change);
	else
		flags |= conf->flags;
	if (flags == dev->flags)
		return 0;
	ret = dev_change_flags(dev, flags);
	if (ret == 0)
		rtmsg_ifinfo(RTM_NEWLINK, dev);
	return ret;
}
