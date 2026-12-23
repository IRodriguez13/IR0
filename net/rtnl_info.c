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

#include <ir0/net.h>
#include <ir0/netdevice.h>
#include <ir0/rtnetlink.h>
#include <string.h>

#define ARPHRD_ETHER		1
#define ARPHRD_LOOPBACK		772
#define IFF_LOWER_UP		0x10000u
#define IF_OPER_UNKNOWN		0
#define IF_OPER_DOWN		2
#define IF_OPER_UP		6
#define RT_SCOPE_UNIVERSE	0
#define RT_SCOPE_HOST		254
#define TX_QUEUE_LEN		1000u

/* The @index-th device in ifindex order. */
static struct net_device *dev_by_position(unsigned int index)
{
	struct net_device *best = NULL;
	struct net_device *dev;
	int floor = 0;
	unsigned int i;

	for (i = 0; i <= index; i++)
	{
		best = NULL;
		for_each_netdev(dev)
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

int rtnl_link_at(unsigned int index, struct rtnl_link_info *out)
{
	struct net_device *dev = dev_by_position(index);
	bool loop;

	if (!dev)
		return -1;
	loop = dev->flags & IFF_LOOPBACK;
	memset(out, 0, sizeof(*out));
	out->ifindex = dev->ifindex;
	out->flags = dev->flags;
	if ((dev->flags & IFF_UP) && netif_carrier_ok(dev))
		out->flags |= IFF_RUNNING | IFF_LOWER_UP;
	out->mtu = dev->mtu;
	out->type = loop ? ARPHRD_LOOPBACK : ARPHRD_ETHER;
	if (!(dev->flags & IFF_UP))
		out->operstate = IF_OPER_DOWN;
	else if (loop)
		out->operstate = IF_OPER_UNKNOWN;
	else
		out->operstate = netif_carrier_ok(dev) ? IF_OPER_UP : IF_OPER_DOWN;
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
	copy_name(out->name, dev->name);
	return 0;
}

static uint8_t prefix_len(uint32_t netmask_be)
{
	uint32_t m = ntohl(netmask_be);
	uint8_t n = 0;

	while (m & 0x80000000u)
	{
		n++;
		m <<= 1;
	}
	return n;
}

/*
 * One address per interface that has one: lo's 127.0.0.1/8, and the
 * stack's configuration on the interface traffic leaves by.
 */
int rtnl_addr_at(unsigned int index, struct rtnl_addr_info *out)
{
	struct net_device *dev;
	unsigned int pos;
	unsigned int seen = 0;

	for (pos = 0; (dev = dev_by_position(pos)); pos++)
	{
		struct ip_config cfg = { 0, 0, 0 };

		if (dev->flags & IFF_LOOPBACK)
		{
			cfg.addr = htonl(0x7f000001u);
			cfg.netmask = htonl(0xff000000u);
		}
		else if (dev == ip_output_dev())
			ip_get_config(&cfg);
		if (!cfg.addr)
			continue;
		if (seen++ != index)
			continue;
		memset(out, 0, sizeof(*out));
		out->ifindex = dev->ifindex;
		out->local = cfg.addr;
		out->prefixlen = prefix_len(cfg.netmask);
		out->scope = dev->flags & IFF_LOOPBACK ? RT_SCOPE_HOST : RT_SCOPE_UNIVERSE;
		out->broadcast = dev->flags & IFF_LOOPBACK ? 0 : (cfg.addr | ~cfg.netmask);
		copy_name(out->label, dev->name);
		return 0;
	}
	return -1;
}
