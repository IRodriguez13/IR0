/* SPDX-License-Identifier: GPL-3.0-only */
/**
 * IR0 Kernel — Core system software
 * Copyright (C) 2026  Iván Rodriguez
 *
 * File: dev.c
 * Description: Network device class core, after Linux net/core/dev.c.
 *
 * One registration path for every NIC (alloc_etherdev + register_netdev),
 * the device list and its lookups, and the operations a caller asks of a
 * device through the core: transmit, poll, interrupt, MTU and address
 * changes. A NULL optional op gets the Linux answer here, so protocols and
 * the pseudo filesystems never test which driver is behind a device.
 */

#include <ir0/cpu.h>
#include <ir0/errno.h>
#include <ir0/klog.h>
#include <ir0/kmem.h>
#include <ir0/mutex.h>
#include <ir0/net.h>
#include <ir0/netdevice.h>
#include "net_internal.h"
#include <string.h>

/* Private area alignment after struct net_device (Linux NETDEV_ALIGN). */
/* dev->state bits (Linux enum netdev_state_t). */
#define LINK_STATE_START	(1UL << 0)	/* dev_open() done */
#define LINK_STATE_NOCARRIER	(1UL << 1)	/* driver: no link */

#define NETDEV_ALIGN	32U
#define NETDEV_PRIV_OFFSET \
	((sizeof(struct net_device) + NETDEV_ALIGN - 1U) & ~(size_t)(NETDEV_ALIGN - 1U))

/*
 * Registered devices, newest first. Drivers register while probing, before
 * interrupts are enabled, so the list has no lock.
 */
static struct net_device *devices;
static int last_ifindex;

static DEFINE_MUTEX(rtnl_mutex);

void rtnl_lock(void)
{
	mutex_lock(&rtnl_mutex);
}

void rtnl_unlock(void)
{
	mutex_unlock(&rtnl_mutex);
}

/**
 * alloc_etherdev - allocate an Ethernet device with @sizeof_priv driver bytes
 *
 * The device starts as Linux ether_setup() leaves it: 1500-byte MTU,
 * IFF_BROADCAST, no IRQ line. netdev_priv() returns the driver area.
 */
struct net_device *alloc_etherdev(size_t sizeof_priv)
{
	struct net_device *dev;
	size_t total_size;

	if (sizeof_priv > SIZE_MAX - NETDEV_PRIV_OFFSET)
		return NULL;
	total_size = NETDEV_PRIV_OFFSET + sizeof_priv;

	dev = kmalloc_aligned(total_size, NETDEV_ALIGN);
	if (!dev)
		return NULL;
	memset(dev, 0, total_size);
	dev->tx_lock = (ir0_spinlock_t)IR0_SPINLOCK_INIT(IR0_LOCK_SUBSYS_INNER);
	dev->mtu = ETH_DATA_LEN;
	dev->flags = IFF_BROADCAST;
	dev->irq = -1;
	return dev;
}

void free_netdev(struct net_device *dev)
{
	if (dev)
		kfree_aligned(dev);
}

void *netdev_priv(const struct net_device *dev)
{
	return (char *)dev + NETDEV_PRIV_OFFSET;
}

/**
 * register_netdev - publish @dev to the stack
 *
 * The device needs a name and an ops table with ndo_start_xmit. Registering
 * the same device twice is a no-op.
 *
 * Return: 0, or -EINVAL for an incomplete device.
 */
/* Linux dev_alloc_name("eth%d"): the first eth<n> no device has. */
static void netdev_name_eth(struct net_device *dev)
{
	struct net_device *curr;
	int n;

	for (n = 0;; n++)
	{
		snprintf(dev->ifname, sizeof(dev->ifname), "eth%d", n);
		for (curr = devices; curr; curr = curr->next)
		{
			if (strcmp(curr->name, dev->ifname) == 0)
				break;
		}
		if (!curr)
			break;
	}
	dev->name = dev->ifname;
}

int register_netdev(struct net_device *dev)
{
	struct net_device *curr;

	if (!dev || !dev->netdev_ops || !dev->netdev_ops->ndo_start_xmit)
		return -EINVAL;

	for (curr = devices; curr; curr = curr->next)
	{
		if (curr == dev)
		{
			klog_info_fmt("NET", "Device already registered: %s",
				      dev->name);
			return 0;
		}
	}

	if (!dev->name)
		netdev_name_eth(dev);
	dev->ifindex = ++last_ifindex;
	dev->next = devices;
	devices = dev;
	if (netdev_register_kobject(dev) != 0)
		klog_info_fmt("NET", "%s: no sysfs directory", dev->name);
	klog_info_fmt("NET", "Registered device: %s", dev->name);
	return 0;
}

void unregister_netdev(struct net_device *dev)
{
	struct net_device **link;

	if (!dev)
		return;
	for (link = &devices; *link; link = &(*link)->next)
	{
		if (*link == dev)
		{
			*link = dev->next;
			dev->next = NULL;
			netdev_unregister_kobject(dev);
			return;
		}
	}
}

struct net_device *first_net_device(void)
{
	return devices;
}

struct net_device *dev_get_by_name(const char *name)
{
	struct net_device *dev;

	if (!name)
		return NULL;
	for_each_netdev(dev)
	{
		if (strcmp(dev->name, name) == 0)
			return dev;
	}
	return NULL;
}

struct net_device *dev_get_by_index(int ifindex)
{
	struct net_device *dev;

	for_each_netdev(dev)
	{
		if (dev->ifindex == ifindex)
			return dev;
	}
	return NULL;
}

/* IFF_RUNNING follows "up with a carrier" (Linux dev_get_flags()). */
static void dev_update_running(struct net_device *dev)
{
	if (netif_running(dev) && netif_carrier_ok(dev))
		dev->flags |= IFF_RUNNING;
	else
		dev->flags &= ~IFF_RUNNING;
}

void netif_carrier_on(struct net_device *dev)
{
	dev->state &= ~LINK_STATE_NOCARRIER;
	dev_update_running(dev);
}

void netif_carrier_off(struct net_device *dev)
{
	dev->state |= LINK_STATE_NOCARRIER;
	dev_update_running(dev);
}

bool netif_carrier_ok(const struct net_device *dev)
{
	return (dev->state & LINK_STATE_NOCARRIER) == 0;
}

bool netif_running(const struct net_device *dev)
{
	return (dev->state & LINK_STATE_START) != 0;
}

/**
 * dev_open - bring @dev up: start the hardware (ndo_open) and set IFF_UP
 *
 * Return: 0, or the driver's ndo_open error (the device stays down).
 */
int dev_open(struct net_device *dev)
{
	int rc;

	if (!dev)
		return -EINVAL;
	if (netif_running(dev))
		return 0;
	if (dev->netdev_ops && dev->netdev_ops->ndo_open)
	{
		rc = dev->netdev_ops->ndo_open(dev);
		if (rc < 0)
			return rc;
	}
	dev->state |= LINK_STATE_START;
	dev->flags |= IFF_UP;
	dev_update_running(dev);
	inetdev_up(dev);
	return 0;
}

/* dev_close - quiesce the hardware (ndo_stop) and clear IFF_UP. */
int dev_close(struct net_device *dev)
{
	if (!dev)
		return -EINVAL;
	if (!netif_running(dev))
		return 0;
	if (dev->netdev_ops && dev->netdev_ops->ndo_stop)
		(void)dev->netdev_ops->ndo_stop(dev);
	dev->state &= ~LINK_STATE_START;
	dev->flags &= ~IFF_UP;
	dev_update_running(dev);
	return 0;
}

/**
 * dev_change_flags - apply interface flags from SIOCSIFFLAGS
 *
 * IFF_UP opens or closes the device; IFF_RUNNING is the core's and is
 * ignored from the caller; every other bit is stored as given.
 */
int dev_change_flags(struct net_device *dev, unsigned int flags)
{
	const unsigned int core = IFF_UP | IFF_RUNNING;

	if (!dev)
		return -EINVAL;
	dev->flags = (flags & ~core) | (dev->flags & core);
	if (flags & IFF_UP)
		return dev_open(dev);
	return dev_close(dev);
}

int dev_set_mtu(struct net_device *dev, int new_mtu)
{
	if (!dev)
		return -EINVAL;
	if (new_mtu < ETH_MIN_MTU || new_mtu > IP_MAX_MTU)
		return -EINVAL;
	dev->mtu = (unsigned int)new_mtu;
	return 0;
}

/**
 * dev_set_mac_address - change the station address through the driver
 *
 * Return: the driver's result, or -EOPNOTSUPP when the card has no
 * ndo_set_mac_address.
 */
int dev_set_mac_address(struct net_device *dev, const uint8_t *addr)
{
	if (!dev || !addr)
		return -EINVAL;
	if (!dev->netdev_ops || !dev->netdev_ops->ndo_set_mac_address)
		return -EOPNOTSUPP;
	return dev->netdev_ops->ndo_set_mac_address(dev, addr);
}

/* ndo_set_mac_address for cards that filter nothing by address. */
int eth_mac_addr(struct net_device *dev, const uint8_t *addr)
{
	memcpy(dev->dev_addr, addr, ETH_ALEN);
	return 0;
}

void netif_poll(struct net_device *dev)
{
	unsigned long flags;
	int seen = 1;
	int now;

	if (!dev->netdev_ops->ndo_poll_controller)
		return;
	flags = irq_save();
	if (atomic_add_return(1, &dev->polls) == 1)
	{
		for (;;)
		{
			dev->netdev_ops->ndo_poll_controller(dev);
			now = atomic_cmpxchg(&dev->polls, seen, 0);
			if (now == seen)
				break;
			seen = now;
		}
	}
	irq_restore(flags);
}

int netif_start_xmit(struct net_device *dev, const void *frame, size_t len)
{
	unsigned long flags = netif_tx_lock(dev);
	int ret = dev->netdev_ops->ndo_start_xmit(dev, frame, len);

	netif_tx_unlock(dev, flags);
	return ret;
}

/* Poll the devices, then process what they queued, in this task. */
void net_stack_poll(void)
{
	struct net_device *dev;

	for_each_netdev(dev)
		netif_poll(dev);
	net_rx_drain();
}

bool net_stack_needs_poll(void)
{
	struct net_device *dev;

	for_each_netdev(dev)
	{
		if (dev->netdev_ops->ndo_poll_controller && dev->irq < 0)
			return true;
	}
	return false;
}

int net_stack_get_irq_line(void)
{
	struct net_device *dev;

	for_each_netdev(dev)
	{
		if (dev->irq >= 0)
			return dev->irq;
	}
	return -1;
}

/*
 * Every interrupt on a line that is not a NIC line polls the devices
 * without a line, so they still receive between idle polls. A NIC line
 * already ran its irq_request() handler.
 */
void net_stack_handle_irq(uint8_t irq)
{
	struct net_device *dev;

	for_each_netdev(dev)
	{
		if (dev->irq == (int)irq)
			return;
	}
	for_each_netdev(dev)
	{
		if (dev->irq < 0)
			netif_poll(dev);
	}
}

int net_dev_init(void)
{
	return loopback_init();
}
