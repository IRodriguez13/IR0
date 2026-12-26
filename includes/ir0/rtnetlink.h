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

#include <config.h>
#include <stddef.h>
#include <stdint.h>
#include <ir0/if_link.h>

/* Linux's protocol of the device events (uevents), group 1 the kernel's. */
#define NETLINK_KOBJECT_UEVENT	15

/* Linux uapi/linux/rtnetlink.h. */
#define RTM_NEWLINK	16
#define RTM_DELLINK	17

struct net;
struct net_device;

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
	int32_t iflink;			/* the other end's index; else its own */
	int32_t link_netnsid;		/* of the namespace that is in, -1: this one */
	char kind[RTNL_KIND_MAX];	/* "": none */
};

/*
 * Linux rtnl_lock(): the configuration of the interfaces changes, and is read
 * as a whole, by one task at a time. It is a mutex: not from an interrupt.
 */
void rtnl_lock(void);
void rtnl_unlock(void);

/* What RTM_NEWLINK says of @dev. rtnl held. */
void rtnl_link_fill(struct net_device *dev, struct rtnl_link_info *out);
/* The @index-th interface of @net (from 0): 0, or -1 past the last. rtnl held. */
int rtnl_link_at(const struct net *net, unsigned int index, struct rtnl_link_info *out);
/*
 * Linux rtmsg_ifinfo(): tell the RTNLGRP_LINK listeners of @dev's namespace
 * that it changed (RTM_NEWLINK) or goes (RTM_DELLINK). rtnl held.
 */
void rtmsg_ifinfo(int type, struct net_device *dev);
/* Queue @len bytes, one datagram, for the socket behind @sink: 0 or -errno. */
int netlink_deliver(void *sink, const uint8_t *msg, size_t len);

/*
 * Answer the messages of @req (@len bytes from port @portid of a socket of
 * @net) into @sink,
 * building each datagram in @scratch (@cap bytes). Rust: net/rtnetlink.rs
 * for NETLINK_ROUTE, net/genetlink.rs for NETLINK_GENERIC.
 */
typedef void (*netlink_rcv_t)(struct net *net, const uint8_t *req, size_t len, uint32_t portid,
			      uint8_t *scratch, size_t cap, void *sink);
void rtnetlink_rcv(struct net *net, const uint8_t *req, size_t len, uint32_t portid, uint8_t *scratch,
		   size_t cap, void *sink);
void genetlink_rcv(struct net *net, const uint8_t *req, size_t len, uint32_t portid, uint8_t *scratch,
		   size_t cap, void *sink);
/*
 * Linux netlink_broadcast(): queue @len bytes for every @protocol socket of
 * @net (NULL: of every namespace) that joined @group (1-based) and wake its readers. Task context, no
 * netlink lock held.
 */
#if CONFIG_ENABLE_NETWORKING
void netlink_broadcast(const struct net *net, int protocol, unsigned int group,
		       const uint8_t *msg, size_t len);
#else
/* Without networking nobody can listen. */
static inline void netlink_broadcast(const struct net *net, int protocol, unsigned int group,
				     const uint8_t *msg, size_t len)
{
	(void)net;
	(void)protocol;
	(void)group;
	(void)msg;
	(void)len;
}
#endif
