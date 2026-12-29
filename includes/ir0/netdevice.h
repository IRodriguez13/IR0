/* SPDX-License-Identifier: GPL-3.0-only */
/**
 * IR0 Kernel — Core system software
 * Copyright (C) 2026  Iván Rodriguez
 *
 * File: netdevice.h
 * Description: Network device class API, after Linux <linux/netdevice.h>.
 *
 * Every NIC driver fills one struct net_device and one const
 * struct net_device_ops and registers it with register_netdev(). Protocols,
 * socket ioctls and the pseudo filesystems use only this header: they never
 * call a driver. An operation a card does not have is a NULL op, and the core
 * answers for it (dev_set_mac_address() returns -EOPNOTSUPP, dev_open() has
 * nothing to start), so callers never test which driver is behind a device.
 */

#pragma once

#include <stdint.h>
#include <stddef.h>
#include <stdbool.h>
#include <ir0/atomic.h>
#include <ir0/cleanup.h>
#include <ir0/device.h>
#include <ir0/refcount.h>
#include <ir0/spinlock.h>

#define ETH_ALEN	6
#define ETH_MIN_MTU	68
#define ETH_DATA_LEN	1500
#define IP_MAX_MTU	65535
#define IFNAMSIZ	16
/* include/uapi/linux/if.h */
#define IF_OPER_UNKNOWN	0
#define IF_OPER_DOWN	2
#define IF_OPER_LOWERLAYERDOWN 3
#define IF_OPER_UP	6

/*
 * Linux uapi netdevice flags (include/uapi/linux/if.h, netdevice(7)):
 * the same bit values, reported through SIOCGIFFLAGS.
 */
#define IFF_UP          0x1
#define IFF_BROADCAST   0x2
#define IFF_DEBUG       0x4
#define IFF_LOOPBACK    0x8
#define IFF_POINTOPOINT 0x10
#define IFF_NOTRAILERS  0x20
#define IFF_RUNNING     0x40
#define IFF_NOARP       0x80
#define IFF_PROMISC     0x100
#define IFF_ALLMULTI    0x200
#define IFF_MULTICAST   0x1000

struct net;
struct net_device;

/*
 * Interface counters (Linux struct net_device_stats subset). The driver
 * counts packets, bytes, errors and FIFO overruns; netif_rx() counts
 * multicast frames and the frames no protocol takes (rx_dropped).
 */
struct net_device_stats
{
	uint64_t rx_packets;
	uint64_t tx_packets;
	uint64_t rx_bytes;
	uint64_t tx_bytes;
	uint64_t rx_errors;
	uint64_t tx_errors;
	uint64_t rx_dropped;
	uint64_t tx_dropped;
	uint64_t rx_fifo_errors;
	uint64_t multicast;
};

/*
 * Driver operations. ndo_start_xmit is mandatory; every other op is optional
 * and NULL means the card does not have it.
 *
 * @ndo_open:            start the hardware when the interface goes up.
 *                       NULL: the probe already left it running.
 * @ndo_stop:            quiesce the hardware when the interface goes down.
 * @ndo_start_xmit:      send one complete Ethernet frame (header included).
 *                       The frame belongs to the caller once this returns.
 *                       Returns 0 or a negative errno.
 * @ndo_set_mac_address: change the station address. NULL: -EOPNOTSUPP.
 *                       eth_mac_addr() suits cards that need no register
 *                       write (they receive in promiscuous mode).
 * @ndo_poll_controller: receive and reap transmit completions. Called only
 *                       through netif_poll(), on one CPU at a time.
 *
 * ndo_start_xmit runs under dev->tx_lock, and so does whatever else touches
 * the transmit ring (netif_tx_lock()).
 */
struct rtnl_link_ops;

struct net_device_ops
{
	int (*ndo_open)(struct net_device *dev);
	int (*ndo_stop)(struct net_device *dev);
	int (*ndo_start_xmit)(struct net_device *dev, const void *frame,
			      size_t len);
	int (*ndo_set_mac_address)(struct net_device *dev, const uint8_t *addr);
	void (*ndo_poll_controller)(struct net_device *dev);
	/* The other end of a pair, with a reference, while there is one. */
	struct net_device *(*ndo_get_peer_dev)(struct net_device *dev);
};

struct net_device
{
	const char *name;		/* NULL: register_netdev() gives eth<n> */
	char ifname[IFNAMSIZ];		/* where that name is kept */
	uint8_t dev_addr[ETH_ALEN];
	unsigned int flags;		/* IFF_*; IFF_UP/IFF_RUNNING owned by the core */
	unsigned int mtu;
	int irq;			/* line from irq_request(), or -1 */
	unsigned long state;		/* link state, see netif_* */
	struct net_device_stats stats;
	const struct net_device_ops *netdev_ops;
	const struct rtnl_link_ops *rtnl_link_ops;	/* NULL: hardware or lo */
	atomic_t polls;			/* netif_poll() calls not answered yet */
	atomic_t poll_owed;		/* the net_rx thread has to poll it */
	ir0_spinlock_t tx_lock;		/* Linux _xmit_lock: the transmit ring */
	int ifindex;			/* set by register_netdev(), of its namespace */
	struct net *net;		/* NULL: not registered; not a reference */
	refcount_t refs;		/* the driver's, the list's, the lookups' */
	/* /sys/class/net/<name>; dev.parent: the bus device, if any. */
	struct device dev;
	struct net_device *next;	/* in its namespace */
	struct net_device *next_polled;
};

/* Allocation and registration (one path for every driver). */
struct net_device *alloc_etherdev(size_t sizeof_priv);
/* The driver's reference goes; the last one frees the device. */
void free_netdev(struct net_device *dev);
void dev_hold(struct net_device *dev);
void dev_put(struct net_device *dev);
void *netdev_priv(const struct net_device *dev);
int register_netdev(struct net_device *dev);
void unregister_netdev(struct net_device *dev);
/* The same with rtnl_lock() held. */
int register_netdevice(struct net_device *dev);
void unregister_netdevice(struct net_device *dev);

/* Receive path: a driver hands every received Ethernet frame to the stack. */
void netif_rx(struct net_device *dev, const void *frame, size_t len);

/*
 * Run ndo_poll_controller: from the driver's interrupt handler, the idle
 * loop and system calls that wait for a frame. One CPU polls a device at a
 * time, with IRQs masked; a call that comes meanwhile, from another CPU or
 * from the receive path itself, makes it poll once more (Linux
 * NAPI_STATE_SCHED and NAPI_STATE_MISSED); after a few times it is the
 * net_rx thread that does.
 */
void netif_poll(struct net_device *dev);

/* Send one frame through the driver, one CPU at a time. */
int netif_start_xmit(struct net_device *dev, const void *frame, size_t len);

static inline unsigned long netif_tx_lock(struct net_device *dev)
{
	return ir0_spin_lock_irqsave(&dev->tx_lock);
}

static inline void netif_tx_unlock(struct net_device *dev, unsigned long flags)
{
	ir0_spin_unlock_irqrestore(&dev->tx_lock, flags);
}

/*
 * Link state, as in Linux: the driver reports the carrier, dev_open() and
 * dev_close() bring the interface up and down, and IFF_RUNNING means up
 * with a carrier. A new device has a carrier until its driver says not.
 */
void netif_carrier_on(struct net_device *dev);
void netif_carrier_off(struct net_device *dev);
/* IFLA_LINK: the interface behind it, itself for most; 0: a lost peer. */
int dev_get_iflink(struct net_device *dev);
/* IFLA_OPERSTATE: an IF_OPER_*. */
int dev_get_operstate(struct net_device *dev);
bool netif_carrier_ok(const struct net_device *dev);
bool netif_running(const struct net_device *dev);

/* Administrative control (SIOCSIF*, in-kernel autoconfiguration). */
int dev_open(struct net_device *dev);

/* The network core at boot, before any driver: init_net and its lo, up. */
int net_dev_init(void);
int dev_close(struct net_device *dev);
int dev_change_flags(struct net_device *dev, unsigned int flags);
int dev_set_mtu(struct net_device *dev, int new_mtu);
int dev_set_mac_address(struct net_device *dev, const uint8_t *addr);
void eth_random_addr(uint8_t *addr);
int eth_mac_addr(struct net_device *dev, const uint8_t *addr);

DEFINE_FREE(dev_put, struct net_device *, if (_T) dev_put(_T))

/* A name an interface may have (Linux dev_valid_name()). */
bool dev_valid_name(const char *name);
/* rtnl held: @dev is named @name; -EEXIST when another one is. */
int dev_change_name(struct net_device *dev, const char *name);
int dev_change_net_namespace(struct net_device *dev, struct net *net,
			     const char *pat);

/* Lookup in a namespace: with a reference the caller drops (dev_put()). */
struct net_device *dev_get_by_name(struct net *net, const char *name);
struct net_device *dev_get_by_index(struct net *net, int ifindex);
/* Its name into the IFNAMSIZ bytes at @name: 0, or -ENODEV. */
int netdev_get_name(struct net *net, char *name, int ifindex);
/* The namespace @dev is in, referenced; NULL when none, or on its way out. */
struct net *dev_get_net(struct net_device *dev);

/* The devices of a namespace, newest first. rtnl held. */
struct net_device *first_net_device(const struct net *net);

static inline struct net_device *next_net_device(const struct net_device *dev)
{
	return dev->next;
}

#define for_each_netdev(net, dev) \
	for ((dev) = first_net_device(net); (dev); (dev) = next_net_device(dev))
