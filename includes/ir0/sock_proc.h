/**
 * IR0 Kernel — Core system software
 * Copyright (C) 2026  Iván Rodriguez
 *
 * This file is part of the IR0 Operating System.
 * Distributed under the terms of the GNU General Public License v3.0.
 * See the LICENSE file in the project root for full license information.
 *
 * File: sock_proc.h
 * Description: Open sockets, for /proc/net
 */

/* SPDX-License-Identifier: GPL-3.0-only */

#pragma once

#include <stddef.h>
#include <stdint.h>

/* One AF_UNIX socket. */
struct sock_unix_snap
{
	unsigned long inode;
	unsigned int refcnt;
	uint8_t type; /* SOCK_* */
	uint8_t st;   /* Linux socket_state */
	int listening;
	char path[108];
	size_t path_len;
	int is_abstract;
};

/*
 * One inet socket: addresses as on the wire, 16 bytes, an IPv4 one as
 * ::ffff:a.b.c.d (0.0.0.0 as ::); ports in host order.
 */
struct sock_inet_snap
{
	uint8_t local_ip[16];
	uint16_t local_port;
	uint8_t rem_ip[16];
	uint16_t rem_port;
	uint8_t st; /* Linux TCP_* state */
	unsigned long inode;
};

/*
 * Call @cb for each socket of a kind until it returns nonzero, which is
 * returned. The inet ones take the family whose sockets are listed
 * (AF_INET or AF_INET6). The sockets are locked: @cb may not use one.
 */
struct net;

int sock_unix_walk(const struct net *net, int (*cb)(const struct sock_unix_snap *s, void *ctx),
		   void *ctx);
int sock_tcp_walk(const struct net *net, int family, int (*cb)(const struct sock_inet_snap *s, void *ctx),
		  void *ctx);
int sock_udp_walk(const struct net *net, int family, int (*cb)(const struct sock_inet_snap *s, void *ctx),
		  void *ctx);
int sock_raw_walk(const struct net *net, int family, int (*cb)(const struct sock_inet_snap *s, void *ctx),
		  void *ctx);
