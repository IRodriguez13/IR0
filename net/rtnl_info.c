/* SPDX-License-Identifier: GPL-3.0-only */
/**
 * IR0 Kernel — Core system software
 * Copyright (C) 2026  Iván Rodriguez
 *
 * File: rtnl_info.c
 * Description: The interfaces and IPv4 addresses that rtnetlink describes,
 * in ifindex order as Linux dumps them: what each RTM_NEWLINK and
 * RTM_NEWADDR carries, read from the devices and the IPv4 configuration.
 */

#include <ir0/if_link.h>
#include <ir0/net.h>
#include <ir0/net_namespace.h>
#include <ir0/netdevice.h>
#include <ir0/rtnetlink.h>
#include <string.h>

#define ARPHRD_ETHER		1
#define ARPHRD_LOOPBACK		772
#define IFF_LOWER_UP		0x10000u
#define RT_SCOPE_UNIVERSE	0
#define RT_SCOPE_HOST		254
#define TX_QUEUE_LEN		1000u

/* The @index-th device of @net in ifindex order. */
static struct net_device *dev_by_position(const struct net *net, unsigned int index)
{
	struct net_device *best = NULL;
	struct net_device *dev;
	int floor = 0;
	unsigned int i;

	for (i = 0; i <= index; i++)
	{
		best = NULL;
		for_each_netdev(net, dev)
		{
			if (dev->ifindex > floor && (!best || dev->ifindex < best->ifindex))
				best = dev;
		}
		if (!best)
			return NULL;
		floor = best->ifindex;
	}
	return best;
}

static void copy_name(char *to, const char *from)
{
	size_t n = from ? strlen(from) : 0;

	if (n >= RTNL_IFNAMSIZ)
		n = RTNL_IFNAMSIZ - 1;
	memcpy(to, from, n);
	to[n] = '\0';
}

void rtnl_link_fill(struct net_device *dev, struct rtnl_link_info *out)
{
	struct net_device *peer __free(dev_put) = NULL;
	bool loop = dev->flags & IFF_LOOPBACK;

	memset(out, 0, sizeof(*out));
	out->ifindex = dev->ifindex;
	out->flags = dev->flags;
	if ((dev->flags & IFF_UP) && netif_carrier_ok(dev))
		out->flags |= IFF_RUNNING | IFF_LOWER_UP;
	out->mtu = dev->mtu;
	out->type = loop ? ARPHRD_LOOPBACK : ARPHRD_ETHER;
	out->operstate = (uint8_t)dev_get_operstate(dev);
	out->addr_len = 6;
	memcpy(out->addr, dev->dev_addr, 6);
	if (!loop)
		memset(out->broadcast, 0xff, 6);
	out->txqlen = loop ? 0 : TX_QUEUE_LEN;
	out->rx_packets = dev->stats.rx_packets;
	out->tx_packets = dev->stats.tx_packets;
	out->rx_bytes = dev->stats.rx_bytes;
	out->tx_bytes = dev->stats.tx_bytes;
	out->rx_errors = dev->stats.rx_errors;
	out->tx_errors = dev->stats.tx_errors;
	out->rx_dropped = dev->stats.rx_dropped;
	out->tx_dropped = dev->stats.tx_dropped;
	copy_name(out->name, dev->name);
	out->iflink = dev_get_iflink(dev);
	out->link_netnsid = -1;
	if (dev->rtnl_link_ops)
		copy_name(out->kind, dev->rtnl_link_ops->kind);
	if (dev->netdev_ops->ndo_get_peer_dev)
		peer = dev->netdev_ops->ndo_get_peer_dev(dev);
	if (peer && peer->net && peer->net != dev->net)
		out->link_netnsid = peernet2id(dev->net, peer->net);
}

int rtnl_link_at(const struct net *net, unsigned int index, struct rtnl_link_info *out)
{
	struct net_device *dev = dev_by_position(net, index);

	if (!dev)
		return -1;
	rtnl_link_fill(dev, out);
	return 0;
}
