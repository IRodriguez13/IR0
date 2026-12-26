/* SPDX-License-Identifier: GPL-3.0-only */
/**
 * IR0 Kernel — Core system software
 * Copyright (C) 2026  Iván Rodriguez
 *
 * File: net_internal.h
 * Description: Protocol registration and frame output shared by the net/
 *              protocol units. Not a public API: drivers and other
 *              subsystems use <ir0/net.h>.
 */

#pragma once

#include <stddef.h>
#include <stdint.h>
#include <ir0/net.h>

/**
 * Protocol handler function type
 * @dev: Network device that received the packet
 * @data: Pointer to protocol payload (after Ethernet/IP headers)
 * @len: Length of protocol payload
 * @priv: Private data passed during registration
 */
typedef void (*net_protocol_handler_t)(struct net_device *dev, const void *data, size_t len, void *priv);

/**
 * Network protocol registration structure
 */
struct net_protocol
{
    const char *name;              /* Protocol name (e.g., "ARP", "IP", "ICMP") */
    uint8_t ipproto;               /* IP protocol number for Layer 3+ protocols (ICMP, TCP, UDP) */
    net_protocol_handler_t handler; /* Handler function */
    void *priv;                    /* Private data passed to handler */
    
    struct net_protocol *next;
};

struct net;

/* lo of a new namespace, down, and its end (drivers/net/loopback.c). rtnl held. */
int loopback_net_init(struct net *net);
void loopback_net_exit(struct net *net);

/*
 * The inet stack (Rust) of a namespace: its addresses, routes and timers,
 * made (0 or -ENOMEM) and dropped with the connections left in it.
 */
int inet_net_init(struct net *net);
void inet_net_exit(struct net *net);
/* What the stack holds for @dev in its namespace goes. rtnl held. */
void inetdev_destroy(struct net_device *dev);
/* @dev->net becomes @net, between two received frames. rtnl held. */
void netdev_set_net(struct net_device *dev, struct net *net);
/* Have the net_rx thread run a round now. Any context. */
void net_rx_kick(void);

/* The veth kind of link (drivers/net/veth.c). */
void veth_init(void);

/* /sys/class/net/<name> (net-sysfs.c). */
int netdev_register_kobject(struct net_device *dev);
void netdev_unregister_kobject(struct net_device *dev);
/* The directory takes the device's new name. */
int netdev_rename_kobject(struct net_device *dev);

/* Protocol Registration API */
int net_register_protocol(struct net_protocol *proto);
struct net_protocol *net_find_protocol_by_ipproto(uint8_t ipproto);

/* Protocol to Driver */
int net_send(struct net_device *dev, uint16_t ethertype, const uint8_t *dest_mac, const void *payload, size_t len);
