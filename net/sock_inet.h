/**
 * IR0 Kernel — Core system software
 * Copyright (C) 2026  Iván Rodriguez
 *
 * This file is part of the IR0 Operating System.
 * Distributed under the terms of the GNU General Public License v3.0.
 * See the LICENSE file in the project root for full license information.
 *
 * File: sock_inet.h
 * Description: What the AF_INET sockets share
 */

/* SPDX-License-Identifier: GPL-3.0-only */

#pragma once

#include "sock.h"

#define INET_EPHEMERAL_FIRST 32768
#define INET_EPHEMERAL_LAST  60999

/* The SOL_IP options every IPv4 socket keeps (Linux struct inet_sock). */
struct inet_opt
{
	int recverr; /* IP_RECVERR; IR0 queues no ICMP errors yet */
};

/* Linux ip_setsockopt() / ip_getsockopt(): -ENOPROTOOPT for another level. */
int inet_setsockopt(struct inet_opt *opt, int level, int name, const void *val,
		    socklen_t len);
int inet_getsockopt(const struct inet_opt *opt, int level, int name, void *val,
		    socklen_t *len);

int tcp_sock_create(struct socket **res);
int udp_sock_create(struct socket **res);
int raw_sock_create(struct socket **res);

/* The length and the family of an address: EINVAL, EAFNOSUPPORT. */
int inet_addr_check(const union sock_kaddr *addr, socklen_t len);
/*
 * An address to bind to: also of this host (EADDRNOTAVAIL), and with a port
 * the caller may use (EACCES).
 */
int inet_bind_check(const union sock_kaddr *addr, socklen_t len);
/* 127.0.0.0/8, 0.0.0.0 and the addresses of the interfaces. */
int inet_addr_local(uint32_t addr_be);
/* Fill an address. Returns its length. */
int inet_name_fill(union sock_kaddr *addr, uint32_t addr_be, uint16_t port);
