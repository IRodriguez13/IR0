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

/* One IPv4 socket: addresses in network order, ports in host order. */
struct sock_inet_snap
{
	uint32_t local_ip;
	uint16_t local_port;
	uint32_t rem_ip;
	uint16_t rem_port;
	uint8_t st; /* Linux TCP_* state */
	unsigned long inode;
};

/*
 * Call @cb for each socket of a kind until it returns nonzero, which is
 * returned. The sockets are locked: @cb may not use one.
 */
int sock_unix_walk(int (*cb)(const struct sock_unix_snap *s, void *ctx),
		   void *ctx);
int sock_tcp_walk(int (*cb)(const struct sock_inet_snap *s, void *ctx),
		  void *ctx);
int sock_udp_walk(int (*cb)(const struct sock_inet_snap *s, void *ctx),
		  void *ctx);
int sock_raw_walk(int (*cb)(const struct sock_inet_snap *s, void *ctx),
		  void *ctx);
