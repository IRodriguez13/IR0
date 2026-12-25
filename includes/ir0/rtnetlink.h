/* SPDX-License-Identifier: GPL-3.0-only */
/**
 * IR0 Kernel — Core system software
 * Copyright (C) 2026  Iván Rodriguez
 *
 * File: rtnetlink.h
 * Description: What the NETLINK_ROUTE socket (net/af_netlink.c, C) and the
 * rtnetlink message handler (net/rtnetlink.rs, Rust) share. Rust parses
 * the requests userspace writes and builds the answers; C owns the
 * sockets, the buffers and the interfaces it describes.
 */

#pragma once

#include <stddef.h>
#include <stdint.h>

#define RTNL_IFNAMSIZ	16

/* One interface, as RTM_NEWLINK describes it. */
struct rtnl_link_info
{
	int32_t ifindex;
	uint32_t flags;			/* IFF_*, with IFF_LOWER_UP when the link is */
	uint32_t mtu;
	uint16_t type;			/* ARPHRD_* */
	uint8_t operstate;		/* IF_OPER_* */
	uint8_t addr_len;
	uint8_t addr[6];
	uint8_t broadcast[6];
	uint32_t txqlen;
	uint64_t rx_packets, tx_packets, rx_bytes, tx_bytes;
	uint64_t rx_errors, tx_errors, rx_dropped, tx_dropped;
	char name[RTNL_IFNAMSIZ];
};

/* One IPv4 address, as RTM_NEWADDR describes it (network byte order). */
struct rtnl_addr_info
{
	int32_t ifindex;
	uint32_t local;
	uint32_t broadcast;		/* 0: none */
	uint8_t prefixlen;
	uint8_t scope;			/* RT_SCOPE_* */
	char label[RTNL_IFNAMSIZ];
};

/* The @index-th interface or address (from 0): 0, or -1 past the last. */
/*
 * Linux rtnl_lock(): the configuration of the interfaces changes, and is read
 * as a whole, by one task at a time. It is a mutex: not from an interrupt.
 */
void rtnl_lock(void);
void rtnl_unlock(void);

int rtnl_link_at(unsigned int index, struct rtnl_link_info *out);
int rtnl_addr_at(unsigned int index, struct rtnl_addr_info *out);
/* Queue @len bytes, one datagram, for the socket behind @sink: 0 or -errno. */
int netlink_deliver(void *sink, const uint8_t *msg, size_t len);

/*
 * Answer the messages of @req (@len bytes from port @portid) into @sink,
 * building each datagram in @scratch (@cap bytes). Rust: net/rtnetlink.rs
 * for NETLINK_ROUTE, net/genetlink.rs for NETLINK_GENERIC.
 */
typedef void (*netlink_rcv_t)(const uint8_t *req, size_t len, uint32_t portid,
			      uint8_t *scratch, size_t cap, void *sink);
void rtnetlink_rcv(const uint8_t *req, size_t len, uint32_t portid, uint8_t *scratch,
		   size_t cap, void *sink);
void genetlink_rcv(const uint8_t *req, size_t len, uint32_t portid, uint8_t *scratch,
		   size_t cap, void *sink);
