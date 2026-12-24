/**
 * IR0 Kernel — Core system software
 * Copyright (C) 2026  Iván Rodriguez
 *
 * This file is part of the IR0 Operating System.
 * Distributed under the terms of the GNU General Public License v3.0.
 * See the LICENSE file in the project root for full license information.
 *
 * File: sock_inet.c
 * Description: AF_INET: which socket for a type and protocol, and addresses
 */

/* SPDX-License-Identifier: GPL-3.0-only */

#include "sock_inet.h"
#include <ir0/capability.h>
#include <ir0/errno.h>
#include <ir0/net.h>
#include <string.h>

#define INET_PROT_SOCK 1024

struct inet_protosw
{
	int type;
	int protocol;
	int is_default; /* protocol 0 means this one */
	int cap;        /* needed to make one, or 0 */
	int (*create)(struct socket **res);
};

static const struct inet_protosw inetsw[] = {
	{ SOCK_STREAM, IPPROTO_TCP, 1, 0, tcp_sock_create },
	{ SOCK_DGRAM, IPPROTO_UDP, 1, 0, udp_sock_create },
	{ SOCK_RAW, IPPROTO_ICMP, 0, CAP_NET_RAW, raw_sock_create },
};

/* Linux inet_create(): an unknown type, then a protocol not of the type. */
static int inet_create(int type, int protocol, struct socket **res)
{
	int err = -ESOCKTNOSUPPORT;
	size_t i;

	for (i = 0; i < sizeof(inetsw) / sizeof(inetsw[0]); i++)
	{
		const struct inet_protosw *p = &inetsw[i];

		if (p->type != type)
			continue;
		err = -EPROTONOSUPPORT;
		if (protocol != p->protocol && !(protocol == 0 && p->is_default))
			continue;
		if (p->cap && !capable(p->cap))
			return -EPERM;
		err = p->create(res);
		if (err == 0)
		{
			(*res)->type = type;
			(*res)->protocol = p->protocol;
		}
		return err;
	}
	return err;
}

int inet_addr_check(const union sock_kaddr *addr, socklen_t len)
{
	if (len < sizeof(struct sockaddr_in))
		return -EINVAL;
	return addr->sin.sin_family == AF_INET ? 0 : -EAFNOSUPPORT;
}

int inet_addr_local(uint32_t addr_be)
{
	struct ip_config cfg;

	ip_get_config(&cfg);
	return addr_be == 0 || (ntohl(addr_be) >> 24) == 127 ||
	       addr_be == cfg.addr;
}

int inet_bind_check(const union sock_kaddr *addr, socklen_t len)
{
	uint16_t port;
	int err = inet_addr_check(addr, len);

	if (err != 0)
		return err;
	if (!inet_addr_local(addr->sin.sin_addr))
		return -EADDRNOTAVAIL;
	port = ntohs(addr->sin.sin_port);
	if (port && port < INET_PROT_SOCK && !capable(CAP_NET_BIND_SERVICE))
		return -EACCES;
	return 0;
}

int inet_name_fill(union sock_kaddr *addr, uint32_t addr_be, uint16_t port)
{
	memset(addr, 0, sizeof(*addr));
	addr->sin.sin_family = AF_INET;
	addr->sin.sin_port = htons(port);
	addr->sin.sin_addr = addr_be;
	return sizeof(struct sockaddr_in);
}

const struct net_proto_family inet_family_ops = {
	.family = AF_INET,
	.create = inet_create,
};

int inet_setsockopt(struct inet_opt *opt, int level, int name, const void *val,
		    socklen_t len)
{
	if (level != IPPROTO_IP || name != IP_RECVERR)
		return -ENOPROTOOPT;
	/* Linux reads an int; a shorter value changes nothing. */
	if (len >= sizeof(int))
		opt->recverr = *(const int *)val != 0;
	return 0;
}

int inet_getsockopt(const struct inet_opt *opt, int level, int name, void *val,
		    socklen_t *len)
{
	int v = opt->recverr;

	if (level != IPPROTO_IP || name != IP_RECVERR)
		return -ENOPROTOOPT;
	if (*len > sizeof(v))
		*len = sizeof(v);
	memcpy(val, &v, *len);
	return 0;
}
