/**
 * IR0 Kernel — Core system software
 * Copyright (C) 2026  Iván Rodriguez
 *
 * This file is part of the IR0 Operating System.
 * Distributed under the terms of the GNU General Public License v3.0.
 * See the LICENSE file in the project root for full license information.
 *
 * File: sock_inet_ioctl.c
 * Description: Linux-compatible SIOCGIF and SIOCSIF plus route ioctls
 *              (netdevice(7)).
 */

/* SPDX-License-Identifier: GPL-3.0-only */

#include <ir0/net_namespace.h>
#include <ir0/sock_inet_ioctl.h>
#include <config.h>
#include <ir0/capability.h>
#include <ir0/compat.h>
#include <ir0/copy_user.h>
#include <ir0/errno.h>
#include <ir0/net.h>
#include <ir0/netdevice.h>
#include <ir0/rtnetlink.h>
#include "ip.h"
#include "net_internal.h"
#include <string.h>

#define IR0_IFNAMSIZ 16
#define IR0_AF_INET 2
#define IR0_ARPHRD_ETHER 1

/* Linux x86-64 ifreq is 40 bytes (IFNAMSIZ + 24-byte union). */
struct ir0_sockaddr
{
	uint16_t sa_family;
	char sa_data[14];
};

struct ir0_ifreq
{
	char ifr_name[IR0_IFNAMSIZ];
	union
	{
		struct ir0_sockaddr addr;
		short flags;
		int mtu;
		int ivalue;
		char pad[24];
	} ifr_ifru;
};

struct ir0_ifconf
{
	int ifc_len;
	union
	{
		char *ifcu_buf;
		struct ir0_ifreq *ifcu_req;
	} ifc_ifcu;
};

/*
 * Linux x86-64 struct rtentry (120 bytes). Offsets verified against glibc
 * <net/route.h>: dst=8 gw=24 genmask=40 flags=56.
 */
struct ir0_rtentry
{
	unsigned long rt_pad1;
	struct ir0_sockaddr rt_dst;
	struct ir0_sockaddr rt_gateway;
	struct ir0_sockaddr rt_genmask;
	unsigned short rt_flags;
	short rt_pad2;
	unsigned long rt_pad3;
	void *rt_pad4;
	short rt_metric;
	char *rt_dev;
	unsigned long rt_mtu;
	unsigned long rt_window;
	unsigned short rt_irtt;
};

/*
 * The three of a 32-bit program. What struct ifreq holds is the same: only
 * the union is as large as a struct ifmap, which has two longs.
 */
#define COMPAT_IFREQ_BYTES 32

struct compat_ifconf
{
	int32_t ifc_len;
	compat_uptr_t ifcbuf;
};

struct compat_rtentry
{
	uint32_t rt_pad1;
	struct ir0_sockaddr rt_dst;
	struct ir0_sockaddr rt_gateway;
	struct ir0_sockaddr rt_genmask;
	uint16_t rt_flags;
	int16_t rt_pad2;
	uint32_t rt_pad3;
	uint8_t rt_tos;
	uint8_t rt_class;
	int16_t rt_pad4;
	int16_t rt_metric;
	compat_uptr_t rt_dev;
	uint32_t rt_mtu;
	uint32_t rt_window;
	uint16_t rt_irtt;
};

static size_t ifreq_bytes(void)
{
	return in_compat_syscall() ? COMPAT_IFREQ_BYTES : sizeof(struct ir0_ifreq);
}

static int get_ifreq(struct ir0_ifreq *ifr, const void *arg)
{
	memset(ifr, 0, sizeof(*ifr));
	return copy_from_user(ifr, arg, ifreq_bytes()) != 0 ? -EFAULT : 0;
}

static int put_ifreq(const struct ir0_ifreq *ifr, void *arg)
{
	return copy_to_user(arg, ifr, ifreq_bytes()) != 0 ? -EFAULT : 0;
}

static int get_ifconf(struct ir0_ifconf *ifc, const void *arg)
{
	struct compat_ifconf compat;

	if (!in_compat_syscall())
		return copy_from_user(ifc, arg, sizeof(*ifc)) != 0 ? -EFAULT : 0;
	if (copy_from_user(&compat, arg, sizeof(compat)) != 0)
		return -EFAULT;
	ifc->ifc_len = compat.ifc_len;
	ifc->ifc_ifcu.ifcu_buf = compat_ptr(compat.ifcbuf);
	return 0;
}

static int get_rtentry(struct ir0_rtentry *rt, const void *arg)
{
	struct compat_rtentry compat;

	if (!in_compat_syscall())
		return copy_from_user(rt, arg, sizeof(*rt)) != 0 ? -EFAULT : 0;
	if (copy_from_user(&compat, arg, sizeof(compat)) != 0)
		return -EFAULT;
	memset(rt, 0, sizeof(*rt));
	rt->rt_dst = compat.rt_dst;
	rt->rt_gateway = compat.rt_gateway;
	rt->rt_genmask = compat.rt_genmask;
	rt->rt_flags = compat.rt_flags;
	rt->rt_metric = compat.rt_metric;
	rt->rt_dev = compat_ptr(compat.rt_dev);
	rt->rt_mtu = compat.rt_mtu;
	rt->rt_window = compat.rt_window;
	rt->rt_irtt = compat.rt_irtt;
	return 0;
}

static struct net_device *sock_find_dev(struct net *net, const char *name)
{
	char nbuf[IR0_IFNAMSIZ + 1];
	size_t i;

	if (!name)
		return NULL;

	for (i = 0; i < IR0_IFNAMSIZ && name[i]; i++)
		nbuf[i] = name[i];
	nbuf[i] = '\0';

	return dev_get_by_name(net, nbuf);
}

static void sock_fill_sockaddr_in(struct ir0_sockaddr *sa, ip4_addr_t ip_be)
{
	memset(sa, 0, sizeof(*sa));
	sa->sa_family = IR0_AF_INET;
	memcpy(sa->sa_data + 2, &ip_be, sizeof(ip_be));
}

static ip4_addr_t sock_sockaddr_in_addr(const struct ir0_sockaddr *sa)
{
	ip4_addr_t ip = 0;

	if (!sa)
		return 0;
	memcpy(&ip, sa->sa_data + 2, sizeof(ip));
	return ip;
}

/* @dev's primary address, all zero when it has none. */
static struct inet_ifa_conf sock_dev_ifa(struct net_device *dev)
{
	struct inet_ifa_conf ifa;

	if (inet_ifa_get(dev, &ifa) < 0)
		memset(&ifa, 0, sizeof(ifa));
	return ifa;
}

static int sock_siocgifconf(struct net *net, void *arg)
{
	struct ir0_ifconf ifc;
	struct net_device *dev;
	char *ubuf;
	const int bytes = (int)ifreq_bytes();
	int need = 0;
	int written = 0;

	if (!arg)
		return -EINVAL;
	if (get_ifconf(&ifc, arg) != 0)
		return -EFAULT;

	dev = first_net_device(net);
	while (dev)
	{
		need += bytes;
		dev = next_net_device(dev);
	}

	ubuf = ifc.ifc_ifcu.ifcu_buf;
	if (!ubuf || ifc.ifc_len <= 0)
	{
		return copy_to_user(arg, &need, sizeof(need)) != 0 ? -EFAULT : 0;
	}

	dev = first_net_device(net);
	while (dev && written + bytes <= ifc.ifc_len)
	{
		struct ir0_ifreq ifr;

		memset(&ifr, 0, sizeof(ifr));
		if (dev->name)
		{
			size_t n = strlen(dev->name);

			if (n >= IR0_IFNAMSIZ)
				n = IR0_IFNAMSIZ - 1;
			memcpy(ifr.ifr_name, dev->name, n);
		}
		sock_fill_sockaddr_in(&ifr.ifr_ifru.addr, sock_dev_ifa(dev).local);
		if (put_ifreq(&ifr, ubuf + written) != 0)
			return -EFAULT;
		written += bytes;
		dev = next_net_device(dev);
	}

	/* ifc_len is first and the pointer stays. */
	return copy_to_user(arg, &written, sizeof(written)) != 0 ? -EFAULT : 0;
}

static int g_if_metric;
static int g_if_txqlen = 1000;

static int sock_siocgifname(struct net *net, void *arg)
{
	struct ir0_ifreq ifr;
	struct net_device *dev;
	int want;

	if (!arg)
		return -EINVAL;
	if (get_ifreq(&ifr, arg) != 0)
		return -EFAULT;

	want = ifr.ifr_ifru.ivalue;
	if (want < 1)
		return -ENODEV;

	for (dev = first_net_device(net); dev; dev = next_net_device(dev))
	{
		if (dev->ifindex == want)
		{
			memset(ifr.ifr_name, 0, sizeof(ifr.ifr_name));
			if (dev->name)
			{
				size_t n = 0;

				while (n < IR0_IFNAMSIZ - 1 && dev->name[n])
				{
					ifr.ifr_name[n] = dev->name[n];
					n++;
				}
			}
			if (put_ifreq(&ifr, arg) != 0)
				return -EFAULT;
			return 0;
		}
	}
	return -ENODEV;
}

static int sock_siocgif_one(struct net *net, uint64_t request, void *arg)
{
	struct ir0_ifreq ifr;
	struct net_device *dev __free(dev_put) = NULL;
	ip4_addr_t ip;
	ip4_addr_t nm;
	ip4_addr_t bcast;
	struct inet_ifa_conf ifa;

	if (!arg)
		return -EINVAL;
	if (get_ifreq(&ifr, arg) != 0)
		return -EFAULT;

	dev = sock_find_dev(net, ifr.ifr_name);
	if (!dev)
		return -ENODEV;

	ifa = sock_dev_ifa(dev);
	ip = ifa.local;
	nm = ifa.netmask;
	bcast = ifa.broadcast;

	switch (request)
	{
	case IR0_SIOCGIFFLAGS:
		ifr.ifr_ifru.flags = (short)(dev->flags & 0xffff);
		if (ifr.ifr_ifru.flags == 0 && ip != 0)
			ifr.ifr_ifru.flags = (short)(IFF_UP | IFF_RUNNING | IFF_BROADCAST);
		break;
	case IR0_SIOCGIFADDR:
		sock_fill_sockaddr_in(&ifr.ifr_ifru.addr, ip);
		break;
	case IR0_SIOCGIFNETMASK:
		sock_fill_sockaddr_in(&ifr.ifr_ifru.addr, nm);
		break;
	case IR0_SIOCGIFBRDADDR:
		sock_fill_sockaddr_in(&ifr.ifr_ifru.addr, bcast);
		break;
	case IR0_SIOCGIFMTU:
		ifr.ifr_ifru.mtu = (int)dev->mtu;
		break;
	case IR0_SIOCGIFHWADDR:
		memset(&ifr.ifr_ifru.addr, 0, sizeof(ifr.ifr_ifru.addr));
		/* <linux/if_arp.h> ARPHRD_LOOPBACK: lo, with an all-zero address. */
		ifr.ifr_ifru.addr.sa_family = dev->flags & IFF_LOOPBACK ? 772 : IR0_ARPHRD_ETHER;
		memcpy(ifr.ifr_ifru.addr.sa_data, dev->dev_addr, 6);
		break;
	case IR0_SIOCGIFINDEX:
		ifr.ifr_ifru.ivalue = dev->ifindex;
		break;
	case IR0_SIOCGIFMETRIC:
		ifr.ifr_ifru.ivalue = g_if_metric;
		break;
	case IR0_SIOCGIFTXQLEN:
		ifr.ifr_ifru.ivalue = g_if_txqlen;
		break;
	default:
		return -ENOTTY;
	}

	if (put_ifreq(&ifr, arg) != 0)
		return -EFAULT;
	return 0;
}

static int sock_siocsif_one(struct net *net, uint64_t request, void *arg)
{
	struct ir0_ifreq ifr;
	struct net_device *dev __free(dev_put) = NULL;
	struct inet_ifa_conf ifa;
	ip4_addr_t ip;

	if (!arg)
		return -EINVAL;
	if (get_ifreq(&ifr, arg) != 0)
		return -EFAULT;

	dev = sock_find_dev(net, ifr.ifr_name);
	if (!dev)
		return -ENODEV;

	switch (request)
	{
	case IR0_SIOCSIFFLAGS:
		return dev_change_flags(dev, (unsigned short)ifr.ifr_ifru.flags);
	case IR0_SIOCSIFADDR:
	case IR0_SIOCSIFNETMASK:
	case IR0_SIOCSIFBRDADDR:
		/*
		 * Linux devinet_ioctl(): a new address takes the class mask and
		 * the subnet broadcast; a new mask recomputes the broadcast.
		 */
		ip = sock_sockaddr_in_addr(&ifr.ifr_ifru.addr);
		ifa = sock_dev_ifa(dev);
		if (request == IR0_SIOCSIFADDR)
			return inet_ifa_set(dev, &(struct inet_ifa_conf){ .local = ip });
		if (!ifa.local)
			return -EADDRNOTAVAIL;
		if (request == IR0_SIOCSIFNETMASK)
		{
			ifa.netmask = ip;
			ifa.broadcast = 0;
		}
		else
			ifa.broadcast = ip;
		return inet_ifa_set(dev, &ifa);
	case IR0_SIOCSIFDSTADDR:
		/* No point-to-point devices: Linux's EINVAL for the others. */
		return -EINVAL;
	case IR0_SIOCSIFMTU:
		return dev_set_mtu(dev, ifr.ifr_ifru.mtu);
	case IR0_SIOCSIFHWADDR:
		return dev_set_mac_address(dev,
					   (const uint8_t *)ifr.ifr_ifru.addr.sa_data);
	case IR0_SIOCSIFMETRIC:
		g_if_metric = ifr.ifr_ifru.ivalue;
		break;
	case IR0_SIOCSIFTXQLEN:
		g_if_txqlen = ifr.ifr_ifru.ivalue;
		break;
	default:
		return -ENOTTY;
	}
	return 0;
}

static int sock_sioc_rt(struct net *net, uint64_t request, void *arg)
{
	struct ir0_rtentry rt;
	struct ip_route_info r;

	if (!arg)
		return -EINVAL;
	if (get_rtentry(&rt, arg) != 0)
		return -EFAULT;

	memset(&r, 0, sizeof(r));
	r.dest = sock_sockaddr_in_addr(&rt.rt_dst);
	r.gateway = sock_sockaddr_in_addr(&rt.rt_gateway);
	r.mask = sock_sockaddr_in_addr(&rt.rt_genmask);
	/* rtentry.rt_metric is the route(8) metric plus one. */
	r.metric = rt.rt_metric > 0 ? (uint32_t)(rt.rt_metric - 1) : 0;
	if (rt.rt_dev)
	{
		char name[IR0_IFNAMSIZ];
		struct net_device *dev __free(dev_put) = NULL;
		long n = strncpy_from_user(name, rt.rt_dev, sizeof(name));

		if (n < 0)
			return n;
		if (n == (long)sizeof(name))
			return -EINVAL;
		dev = dev_get_by_name(net, name);
		if (!dev)
			return -ENODEV;
		r.ifindex = dev->ifindex;
	}
	if (request == IR0_SIOCADDRT)
		return ip_route_add(net, &r);
	if (request == IR0_SIOCDELRT)
		return ip_route_del(net, &r);
	return -ENOTTY;
}

static int64_t sock_inet_ioctl_locked(struct net *net, uint64_t request, void *arg)
{
	switch (request)
	{
	case IR0_SIOCGIFCONF:
		return sock_siocgifconf(net, arg);
	case IR0_SIOCGIFNAME:
		return sock_siocgifname(net, arg);
	case IR0_SIOCGIFFLAGS:
	case IR0_SIOCGIFADDR:
	case IR0_SIOCGIFBRDADDR:
	case IR0_SIOCGIFNETMASK:
	case IR0_SIOCGIFMTU:
	case IR0_SIOCGIFHWADDR:
	case IR0_SIOCGIFINDEX:
	case IR0_SIOCGIFMETRIC:
	case IR0_SIOCGIFTXQLEN:
		return sock_siocgif_one(net, request, arg);
	case IR0_SIOCSIFFLAGS:
	case IR0_SIOCSIFADDR:
	case IR0_SIOCSIFDSTADDR:
	case IR0_SIOCSIFBRDADDR:
	case IR0_SIOCSIFNETMASK:
	case IR0_SIOCSIFMTU:
	case IR0_SIOCSIFHWADDR:
	case IR0_SIOCSIFMETRIC:
	case IR0_SIOCSIFTXQLEN:
		return sock_siocsif_one(net, request, arg);
	case IR0_SIOCADDRT:
	case IR0_SIOCDELRT:
		return sock_sioc_rt(net, request, arg);
	default:
		return -ENOTTY;
	}
}

/* Linux devinet_ioctl(), dev_ioctl() and ip_rt_ioctl(): who may change it. */
static int sock_ioctl_changes(uint64_t request)
{
	switch (request)
	{
	case IR0_SIOCSIFFLAGS:
	case IR0_SIOCSIFADDR:
	case IR0_SIOCSIFDSTADDR:
	case IR0_SIOCSIFBRDADDR:
	case IR0_SIOCSIFNETMASK:
	case IR0_SIOCSIFMTU:
	case IR0_SIOCSIFHWADDR:
	case IR0_SIOCSIFMETRIC:
	case IR0_SIOCSIFTXQLEN:
	case IR0_SIOCADDRT:
	case IR0_SIOCDELRT:
		return 1;
	default:
		return 0;
	}
}

int64_t sock_inet_ioctl(struct net *net, uint64_t request, void *arg)
{
	int64_t ret;

	if (sock_ioctl_changes(request) && !net_capable(net, CAP_NET_ADMIN))
		return -EPERM;
	rtnl_lock();
	ret = sock_inet_ioctl_locked(net, request, arg);
	rtnl_unlock();
	return ret;
}
