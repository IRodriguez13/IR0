/* SPDX-License-Identifier: GPL-3.0-only */
/**
 * IR0 Kernel — Core system software
 * Copyright (C) 2025  Iván Rodriguez
 *
 * This file is part of the IR0 Operating System.
 * Distributed under the terms of the GNU General Public License v3.0.
 * See the LICENSE file in the project root for full license information.
 *
 * File: net.h
 * Description: Common networking types and macros for IR0 networking implementation.
 */

#pragma once

#include <stdint.h>
#include <stddef.h>
#include <stdbool.h>

/* Network order is big-endian; host order belongs to the selected ISA. */
static inline uint16_t ir0_host_to_be16(uint16_t value)
{
#if __BYTE_ORDER__ == __ORDER_LITTLE_ENDIAN__
	return __builtin_bswap16(value);
#else
	return value;
#endif
}

static inline uint32_t ir0_host_to_be32(uint32_t value)
{
#if __BYTE_ORDER__ == __ORDER_LITTLE_ENDIAN__
	return __builtin_bswap32(value);
#else
	return value;
#endif
}

/* Which net.ipv4.tcp_* tcp_sysctl_show() and tcp_sysctl_store() take. */
#define TCP_SYSCTL_KEEPALIVE_TIME	0U
#define TCP_SYSCTL_KEEPALIVE_INTVL	1U
#define TCP_SYSCTL_KEEPALIVE_PROBES	2U
#define TCP_SYSCTL_RETRIES2		3U
#define TCP_SYSCTL_SYN_RETRIES		4U
#define TCP_SYSCTL_ORPHAN_RETRIES	5U

#define htons(n) ir0_host_to_be16((uint16_t)(n))
#define ntohs(n) ir0_host_to_be16((uint16_t)(n))
#define htonl(n) ir0_host_to_be32((uint32_t)(n))
#define ntohl(n) ir0_host_to_be32((uint32_t)(n))

/* Common Ethernet Types */
#define ETHERTYPE_IP 0x0800
#define ETHERTYPE_ARP 0x0806
#define ETHERTYPE_IPV6 0x86DD

/* Common IP Protocol Numbers */
#define IPPROTO_ICMP 1
#define IPPROTO_TCP 6
#define IPPROTO_UDP 17
#define IPPROTO_RAW 255

/* Ethernet header (14 bytes) */
struct eth_header
{
    uint8_t dest[6];
    uint8_t src[6];
    uint16_t type;
} __attribute__((packed));

/* IPv4 Address type */
typedef uint32_t ip4_addr_t;

/* MAC Address type */
typedef uint8_t mac_addr_t[6];

struct net;
struct net_device;

/* Network Stack Initialization */
int init_net_stack(void);
/* Probe the configured NIC drivers (drivers/net/net_drivers.c). */
int net_stack_probe_drivers(void);
/* ip=dhcp on the command line: start a task that asks for a lease. */
void ip_auto_config(void);
/* That task's work (net/dhcp.rs): 0 once a lease is applied. */
int dhcp_auto_config(void);
/* Linux /proc/net/pnp into @buf: its length, or -errno. */
int ip_pnp_show(char *buf, size_t len);
/* The caller's net.ipv4.ping_group_range (net/ping.rs) into @buf: its length, or -errno. */
int ping_group_range_show(char *buf, size_t len);
/* Set the caller's net.ipv4.ping_group_range from the @len bytes of text at @buf. */
int ping_group_range_store(const char *buf, size_t len);
/* The caller's net.ipv4.tcp_* (net/tcp.rs), one TCP_SYSCTL_*: as ping_group_range. */
int tcp_sysctl_show(char *buf, size_t len, unsigned int which);
int tcp_sysctl_store(const char *buf, size_t len, unsigned int which);

/*
 * Run every device's ndo_poll_controller: receive without waiting for an
 * interrupt (idle loop, protocol waits).
 */
void net_stack_poll(void);
/*
 * A device has no interrupt line: what it receives comes in only when
 * someone runs net_stack_poll(), so a waiter on a socket looks again on
 * every tick (POLL_BUSY_LOOP) instead of sleeping until a wake.
 */
bool net_stack_needs_poll(void);

/* Poll the devices that netif_poll() left before they were quiet: the net_rx
 * thread, in each round. */
void net_poll_owed(void);
/*
 * The inet stack is Rust (net/core.rs and the protocols beside it).
 * net_rx_drain() processes the frames drivers queued and the due timers,
 * in task context; net_rx_thread() is the kernel thread that does it after
 * interrupts and timeouts. ip_deliver_proto() hands a packet for this host
 * to a protocol of @proto in C: 0, or -ENOPROTOOPT when none takes it.
 */
void net_rx_drain(void);
void net_rx_thread(void);
void net_rx_start(void);
int ip_deliver_proto(struct net_device *dev, uint8_t proto, const void *payload,
		     size_t len, ip4_addr_t src, ip4_addr_t dst, uint8_t ttl);

/*
 * x86 PIC bridge: the first NIC IRQ line to unmask, and the hook the ISR
 * runs after irq_dispatch() that polls the devices without a line on every
 * interrupt that is not a NIC line.
 */
int net_stack_get_irq_line(void);
void net_stack_handle_irq(uint8_t irq);

/* The primary IPv4 address of an interface, network byte order. */
struct inet_ifa_conf
{
	ip4_addr_t local;
	ip4_addr_t netmask;
	ip4_addr_t broadcast;		/* 0: none */
};

/*
 * The device of @net a limited broadcast leaves by without a route: the first
 * that is not loopback, with a reference (dev_put()). NULL: none.
 */
struct net_device *ip_output_dev(struct net *net);

/* @dev's primary address: 0, or -EADDRNOTAVAIL when it has none. */
int inet_ifa_get(struct net_device *dev, struct inet_ifa_conf *out);
/*
 * Linux devinet_ioctl(): @dev's primary address replaced (local 0: removed);
 * a netmask 0 is the address class's, a broadcast 0 the subnet's.
 */
int inet_ifa_set(struct net_device *dev, const struct inet_ifa_conf *conf);
/* Linux inetdev_event(NETDEV_UP): lo gets 127.0.0.1/8. */
void inetdev_up(struct net_device *dev);

/* One route of the main table (/proc/net/route, SIOCADDRT, SIOCDELRT). */
struct ip_route_info
{
	ip4_addr_t dest;
	ip4_addr_t mask;
	ip4_addr_t gateway;		/* 0: on link */
	int ifindex;			/* 0: by the gateway's subnet */
	uint32_t metric;
};

int ip_route_walk(struct net *net, int (*cb)(const struct ip_route_info *r, void *ctx), void *ctx);
/* One IPv6 address of an interface (/proc/net/if_inet6). */
struct inet6_ifaddr_info
{
	uint8_t addr[16];
	int ifindex;
	uint8_t prefixlen;
	uint8_t scope;			/* Linux ipv6_addr_scope(): IPV6_ADDR_SCOPE_* */
	uint32_t flags;			/* IFA_F_* */
};

/* One route of the IPv6 main table (/proc/net/ipv6_route). */
struct ip6_route_info
{
	uint8_t dst[16];
	uint8_t gateway[16];		/* :: on link */
	int ifindex;
	uint8_t prefixlen;
	uint32_t metric;
	uint32_t flags;			/* Linux RTF_* */
};

/* Each IPv6 address, or route, of @net until @cb returns nonzero (then -1). */
int inet6_addr_walk(struct net *net, int (*cb)(const struct inet6_ifaddr_info *a, void *ctx), void *ctx);
int ip6_route_walk(struct net *net, int (*cb)(const struct ip6_route_info *r, void *ctx), void *ctx);
/* SIOCADDRT: EEXIST for a route already there. */
int ip_route_add(struct net *net, const struct ip_route_info *r);
/* SIOCDELRT: the route of that prefix whose non-zero fields match. */
int ip_route_del(struct net *net, const struct ip_route_info *r);

