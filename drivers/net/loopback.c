/* SPDX-License-Identifier: GPL-3.0-only */
/**
 * IR0 Kernel — Core system software
 * Copyright (C) 2026  Iván Rodriguez
 *
 * File: loopback.c
 * Description: lo, as Linux drivers/net/loopback.c makes it: the first
 * interface (ifindex 1), up from boot, 127.0.0.1/8, MTU 65536. What it
 * sends comes straight back in. The IPv4 stack delivers 127/8 itself
 * without a device; lo is how userspace sees that interface (getifaddrs,
 * netdevice(7) ioctls, /sys/class/net, rtnetlink).
 */

#include <ir0/errno.h>
#include <ir0/netdevice.h>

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

int loopback_init(void)
{
	struct net_device *dev = alloc_etherdev(0);
	int ret;

	if (!dev)
		return -ENOMEM;
	dev->name = "lo";
	dev->mtu = LOOPBACK_MTU;
	dev->flags = IFF_LOOPBACK;
	dev->netdev_ops = &loopback_ops;
	ret = register_netdev(dev);
	if (ret)
	{
		free_netdev(dev);
		return ret;
	}
	netif_carrier_on(dev);
	return dev_open(dev);
}
