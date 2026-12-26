/* SPDX-License-Identifier: GPL-3.0-only */
/**
 * IR0 Kernel — Core system software
 * Copyright (C) 2026  Iván Rodriguez
 *
 * File: loopback.c
 * Description: lo, as Linux drivers/net/loopback.c makes it: the first
 * interface (ifindex 1) of each network namespace, up from boot in the
 * initial one and down in the others, 127.0.0.1/8 once up, MTU 65536. What it
 * sends comes straight back in. The IPv4 stack delivers 127/8 itself
 * without a device; lo is how userspace sees that interface (getifaddrs,
 * netdevice(7) ioctls, /sys/class/net, rtnetlink).
 */

#include <ir0/errno.h>
#include <ir0/net_namespace.h>
#include <ir0/netdevice.h>
#include <net/net_internal.h>

#define LOOPBACK_MTU	65536u

static int loopback_xmit(struct net_device *dev, const void *frame, size_t len)
{
	dev->stats.tx_packets++;
	dev->stats.tx_bytes += len;
	dev->stats.rx_packets++;
	dev->stats.rx_bytes += len;
	netif_rx(dev, frame, len);
	return 0;
}

static const struct net_device_ops loopback_ops = {
	.ndo_start_xmit = loopback_xmit,
};

int loopback_net_init(struct net *net)
{
	struct net_device *dev = alloc_etherdev(0);
	int ret;

	if (!dev)
		return -ENOMEM;
	dev->name = "lo";
	dev->mtu = LOOPBACK_MTU;
	dev->flags = IFF_LOOPBACK;
	dev->netdev_ops = &loopback_ops;
	dev->net = net;
	ret = register_netdevice(dev);
	if (ret)
	{
		free_netdev(dev);
		return ret;
	}
	netif_carrier_on(dev);
	net->loopback_dev = dev;
	return 0;
}

void loopback_net_exit(struct net *net)
{
	struct net_device *dev = net->loopback_dev;

	unregister_netdevice(dev);
	net->loopback_dev = NULL;
	free_netdev(dev);
}
