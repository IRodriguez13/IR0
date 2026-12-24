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

struct net_device;

/* Network Stack Initialization */
int init_net_stack(void);
/* Probe the configured NIC drivers (drivers/net/net_drivers.c). */
int net_stack_probe_drivers(void);
/* ip=dhcp on the command line: start a task that asks for a lease. */
void ip_auto_config(void);
/* That task's work (net/dhcp.rs): 0 once a lease is applied. */
int dhcp_auto_config(void);

/*
 * Run every device's ndo_poll_controller: receive without waiting for an
 * interrupt (idle loop, protocol waits).
 */
void net_stack_poll(void);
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
/* An ICMP message, as received, to the raw ICMP sockets (net/sock_raw.c). */
void raw_sock_deliver(uint32_t src_ip, uint32_t dest_ip, uint8_t ttl,
		      const void *icmp, size_t len);
/* A UDP payload to the socket of @dest_port (net/sock_udp.c); 0: none. */
int udp_sock_deliver(uint32_t src_ip, uint16_t src_port, uint16_t dest_port,
		     const void *data, size_t len);

/*
 * x86 PIC bridge: the first NIC IRQ line to unmask, and the hook the ISR
 * runs after irq_dispatch() that polls the devices without a line on every
 * interrupt that is not a NIC line.
 */
int net_stack_get_irq_line(void);
void net_stack_handle_irq(uint8_t irq);

/* IPv4 interface configuration, network byte order. Owned by net/ip.c. */
struct ip_config
{
	ip4_addr_t addr;
	ip4_addr_t netmask;
	ip4_addr_t gateway;
};

/*
 * The device IPv4 traffic leaves by: the first that is not loopback (one
 * interface carries every route; 127/8 never reaches a device). NULL: none.
 */
struct net_device *ip_output_dev(void);
void ip_get_config(struct ip_config *cfg);
void ip_set_config(const struct ip_config *cfg);

/* Soft route table walk (feeds /proc/net/route, proc(5)). */
int ip_route_walk(int (*cb)(ip4_addr_t dest, ip4_addr_t mask, ip4_addr_t gw,
			     void *ctx),
		  void *ctx);
int ip_routes_seed_from_globals(void);

/* The source address of what leaves by @dev (Linux inet_select_addr()). */
ip4_addr_t inet_select_addr(struct net_device *dev);
