/* SPDX-License-Identifier: GPL-3.0-only */
/**
 * IR0 Kernel — Core system software
 * Copyright (C) 2026  Iván Rodriguez
 *
 * File: if_link.h
 * Description: The kinds of virtual interface RTM_NEWLINK makes, after the
 * rtnl_link_ops of Linux <net/rtnetlink.h>. net/rtnetlink.rs parses the
 * request; a driver registers its kind and never sees a message.
 */

#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define RTNL_IFNAMSIZ	16
#define RTNL_KIND_MAX	16	/* of an IFLA_INFO_KIND, with its NUL */

struct net;
struct net_device;

/* One interface to make, as the attributes of a request give it. */
struct rtnl_link_conf
{
	struct net *net;		/* where it goes */
	char name[RTNL_IFNAMSIZ];	/* "": the kind's next free one */
	bool has_addr;			/* else the driver's own */
	uint8_t addr[6];
	uint32_t mtu;			/* 0: the driver's own */
	int32_t ifindex;		/* 0: the next one */
	uint32_t flags;			/* IFF_*, under the change mask */
	uint32_t change;
};

struct rtnl_link_ops
{
	const char *kind;
	/* Make the link and, for a kind with two ends, its @peer. */
	int (*newlink)(const struct rtnl_link_conf *conf, const struct rtnl_link_conf *peer);
	/* Unregister and free it, with its peer. */
	void (*dellink)(struct net_device *dev);
	struct rtnl_link_ops *next;
};

/* A kind of link, from boot on. */
void rtnl_link_register(struct rtnl_link_ops *ops);

/* All below with rtnl held. */

/*
 * Linux rtnl_newlink_create() and rtnl_dellink(). A @kind nobody registered
 * and a device that is not of one: -EOPNOTSUPP.
 */
int rtnl_newlink(const char *kind, const struct rtnl_link_conf *conf,
		 const struct rtnl_link_conf *peer);
int rtnl_dellink(struct net_device *dev);

/*
 * For the drivers: publish @dev as @conf says, named after @pat when it
 * gives no name; then its flags (Linux rtnl_configure_link()).
 */
int rtnl_register_link(struct net_device *dev, const struct rtnl_link_conf *conf,
		       const char *pat);
int rtnl_configure_link(struct net_device *dev, const struct rtnl_link_conf *conf);
