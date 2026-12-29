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
#include <ir0/net_namespace.h>
#include <ir0/netdevice.h>
#include <ir0/random.h>
#include <ir0/rtnetlink.h>
#include <ir0/sched.h>
#include "net_internal.h"
#include <string.h>

/* dev->state bits (Linux enum netdev_state_t). */
#define LINK_STATE_START	(1UL << 0)	/* dev_open() done */
#define LINK_STATE_NOCARRIER	(1UL << 1)	/* driver: no link */

/* Passes of netif_poll() over a device at a time, with interrupts off. */
#define POLL_PASSES	8

/* Private area alignment after struct net_device (Linux NETDEV_ALIGN). */
#define NETDEV_ALIGN	32U
#define NETDEV_PRIV_OFFSET \
	((sizeof(struct net_device) + NETDEV_ALIGN - 1U) & ~(size_t)(NETDEV_ALIGN - 1U))

/*
 * The device list of every namespace, and which namespace a device is in:
 * writers also hold rtnl, so a reader needs one of the two. A leaf.
 */
static ir0_spinlock_t dev_base_lock = IR0_SPINLOCK_INIT(IR0_LOCK_SUBSYS_LEAF);

/*
 * The cards the stack polls or takes interrupts from, whatever namespace
 * they are in. Drivers register while probing, before interrupts are
 * enabled, and stay: the list has no lock.
 */
static struct net_device *polled_devices;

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
	refcount_set(&dev->refs, 1);
	return dev;
}

void dev_hold(struct net_device *dev)
{
	refcount_inc(&dev->refs);
}

void dev_put(struct net_device *dev)
{
	if (dev && refcount_dec_and_test(&dev->refs))
		kfree_aligned(dev);
}

void free_netdev(struct net_device *dev)
{
	dev_put(dev);
}

void *netdev_priv(const struct net_device *dev)
{
	return (char *)dev + NETDEV_PRIV_OFFSET;
}

struct net_device *first_net_device(const struct net *net)
{
	return net->dev_base;
}

/* The device of @net named @name. rtnl or dev_base_lock held. */
static struct net_device *dev_find_name(const struct net *net, const char *name)
{
	struct net_device *dev;

	for_each_netdev(net, dev)
	{
		if (strcmp(dev->name, name) == 0)
			return dev;
	}
	return NULL;
}

/* The same by index. */
static struct net_device *dev_find_index(const struct net *net, int ifindex)
{
	struct net_device *dev;

	for_each_netdev(net, dev)
	{
		if (dev->ifindex == ifindex)
			return dev;
	}
	return NULL;
}

struct net_device *dev_get_by_name(struct net *net, const char *name)
{
	struct net_device *dev;
	unsigned long flags;

	if (!name)
		return NULL;
	flags = ir0_spin_lock_irqsave(&dev_base_lock);
	dev = dev_find_name(net, name);
	if (dev)
		dev_hold(dev);
	ir0_spin_unlock_irqrestore(&dev_base_lock, flags);
	return dev;
}

struct net_device *dev_get_by_index(struct net *net, int ifindex)
{
	unsigned long flags = ir0_spin_lock_irqsave(&dev_base_lock);
	struct net_device *dev = dev_find_index(net, ifindex);

	if (dev)
		dev_hold(dev);
	ir0_spin_unlock_irqrestore(&dev_base_lock, flags);
	return dev;
}

int netdev_get_name(struct net *net, char *name, int ifindex)
{
	unsigned long flags = ir0_spin_lock_irqsave(&dev_base_lock);
	const struct net_device *dev = dev_find_index(net, ifindex);

	if (dev)
		strcpy(name, dev->name);
	ir0_spin_unlock_irqrestore(&dev_base_lock, flags);
	return dev ? 0 : -ENODEV;
}

struct net_device *ip_output_dev(struct net *net)
{
	unsigned long flags = ir0_spin_lock_irqsave(&dev_base_lock);
	struct net_device *dev;

	for_each_netdev(net, dev)
	{
		if (!(dev->flags & IFF_LOOPBACK))
		{
			dev_hold(dev);
			break;
		}
	}
	ir0_spin_unlock_irqrestore(&dev_base_lock, flags);
	return dev;
}

struct net *dev_get_net(struct net_device *dev)
{
	unsigned long flags = ir0_spin_lock_irqsave(&dev_base_lock);
	struct net *net = maybe_get_net(dev->net);

	ir0_spin_unlock_irqrestore(&dev_base_lock, flags);
	return net;
}

/* Linux dev_valid_name(). */
bool dev_valid_name(const char *name)
{
	size_t i;

	if (!name[0] || strcmp(name, ".") == 0 || strcmp(name, "..") == 0)
		return false;
	for (i = 0; name[i]; i++)
	{
		if (i == IFNAMSIZ - 1 || name[i] == '/' || name[i] == ':' ||
		    (unsigned char)name[i] <= ' ')
			return false;
	}
	return true;
}

/*
 * Linux dev_prep_valid_name(): the name @dev takes in @net when it is to be
 * @name, where a "%d" stands for the first number that is free. rtnl held.
 */
static int dev_prep_name(const struct net *net, const struct net_device *dev,
			 const char *name, char buf[IFNAMSIZ])
{
	const char *number = strstr(name, "%d");
	const struct net_device *other;
	int n;

	if (!dev_valid_name(name))
		return -EINVAL;
	for (n = 0;; n++)
	{
		if (number)
		{
			int len = snprintf(buf, IFNAMSIZ, "%.*s%d%s",
					   (int)(number - name), name, n,
					   number + 2);

			if (len >= IFNAMSIZ)
				return -ENFILE;
		}
		else
			strcpy(buf, name);
		other = dev_find_name(net, buf);
		if (!other || other == dev)
			break;
		if (!number)
			return -EEXIST;
	}
	return 0;
}

static void dev_set_name(struct net_device *dev, const char *name)
{
	strcpy(dev->ifname, name);
	dev->name = dev->ifname;
}

/* @dev joins @net's list, with the next index if its own is taken there. */
static void list_netdevice(struct net *net, struct net_device *dev)
{
	unsigned long flags = ir0_spin_lock_irqsave(&dev_base_lock);

	while (dev->ifindex <= 0 || dev_find_index(net, dev->ifindex))
		dev->ifindex = ++net->last_ifindex;
	dev->next = net->dev_base;
	net->dev_base = dev;
	ir0_spin_unlock_irqrestore(&dev_base_lock, flags);
}

static void unlist_netdevice(struct net *net, struct net_device *dev)
{
	unsigned long flags = ir0_spin_lock_irqsave(&dev_base_lock);
	struct net_device **link;

	for (link = &net->dev_base; *link; link = &(*link)->next)
	{
		if (*link == dev)
		{
			*link = dev->next;
			dev->next = NULL;
			break;
		}
	}
	ir0_spin_unlock_irqrestore(&dev_base_lock, flags);
}

static void poll_list_add(struct net_device *dev)
{
	if (!dev->netdev_ops->ndo_poll_controller && dev->irq < 0)
		return;
	dev->next_polled = polled_devices;
	polled_devices = dev;
}

static void poll_list_del(const struct net_device *dev)
{
	struct net_device **link;

	for (link = &polled_devices; *link; link = &(*link)->next_polled)
	{
		if (*link == dev)
		{
			*link = dev->next_polled;
			return;
		}
	}
}

/**
 * register_netdevice - publish @dev to the stack of its namespace
 *
 * The device needs an ops table with ndo_start_xmit, but for lo, which the
 * stack serves itself; it goes to dev->net, init_net when that is NULL, and
 * is named eth<n> when it has no name.
 * Registering the same device twice is a no-op. rtnl held.
 *
 * Return: 0, -EINVAL for an incomplete device or a bad name, -EEXIST for a
 * name that is taken.
 */
int register_netdevice(struct net_device *dev)
{
	char name[IFNAMSIZ];
	struct net *net;
	int ret;

	if (!dev || !dev->netdev_ops ||
	    (!dev->netdev_ops->ndo_start_xmit && !(dev->flags & IFF_LOOPBACK)))
		return -EINVAL;
	net = dev->net ? dev->net : &init_net;
	if (dev->ifindex && dev_find_index(net, dev->ifindex) == dev)
	{
		klog_info_fmt("NET", "Device already registered: %s",
			      dev->name);
		return 0;
	}
	ret = dev_prep_name(net, dev, dev->name ? dev->name : "eth%d", name);
	if (ret)
		return ret;
	dev_set_name(dev, name);
	dev->net = net;
	dev_hold(dev);
	list_netdevice(net, dev);
	poll_list_add(dev);
	if (netdev_register_kobject(dev) != 0)
		klog_info_fmt("NET", "%s: no sysfs directory", dev->name);
	rtmsg_ifinfo(RTM_NEWLINK, dev);
	return 0;
}

int register_netdev(struct net_device *dev)
{
	int ret;

	rtnl_lock();
	ret = register_netdevice(dev);
	rtnl_unlock();
	if (ret == 0)
		klog_info_fmt("NET", "Registered device: %s", dev->name);
	return ret;
}

/* @dev leaves its namespace: nothing there names it any more. rtnl held. */
static void netdev_leave(struct net_device *dev)
{
	(void)dev_close(dev);
	unlist_netdevice(dev->net, dev);
	inetdev_destroy(dev);
	rtmsg_ifinfo(RTM_DELLINK, dev);
	netdev_unregister_kobject(dev);
}

void unregister_netdevice(struct net_device *dev)
{
	if (!dev || !dev->net || dev_find_index(dev->net, dev->ifindex) != dev)
		return;
	netdev_leave(dev);
	poll_list_del(dev);
	netdev_set_net(dev, NULL);
	dev->ifindex = 0;
	dev_put(dev);
}

void unregister_netdev(struct net_device *dev)
{
	rtnl_lock();
	unregister_netdevice(dev);
	rtnl_unlock();
}

/**
 * dev_change_net_namespace - move @dev to @net (Linux function of that name)
 *
 * It goes down and loses its addresses. It keeps its name and its index
 * where they are free in @net; else it is named after @pat, or stays with
 * -EEXIST when @pat is NULL. lo does not move: -EINVAL. rtnl held.
 */
int dev_change_net_namespace(struct net_device *dev, struct net *net,
			     const char *pat)
{
	char name[IFNAMSIZ];
	int ret;

	if (dev->flags & IFF_LOOPBACK)
		return -EINVAL;
	if (dev->net == net)
		return 0;
	ret = dev_prep_name(net, dev, dev->name, name);
	if (ret == -EEXIST && pat)
		ret = dev_prep_name(net, dev, pat, name);
	if (ret)
		return ret;
	netdev_leave(dev);
	dev_set_name(dev, name);
	netdev_set_net(dev, net);
	list_netdevice(net, dev);
	if (netdev_register_kobject(dev) != 0)
		klog_info_fmt("NET", "%s: no sysfs directory", dev->name);
	rtmsg_ifinfo(RTM_NEWLINK, dev);
	return 0;
}

/* Linux dev_change_name(): @dev is @name from now on. rtnl held. */
int dev_change_name(struct net_device *dev, const char *name)
{
	char buf[IFNAMSIZ];
	int ret;

	if (strcmp(dev->name, name) == 0)
		return 0;
	ret = dev_prep_name(dev->net, dev, name, buf);
	if (ret)
		return ret;
	dev_set_name(dev, buf);
	return netdev_rename_kobject(dev);
}

/*
 * Guards dev->state and dev->flags: the administrator changes them in task
 * context, the driver's link interrupt on any CPU.
 */
static ir0_spinlock_t link_lock = IR0_SPINLOCK_INIT(IR0_LOCK_SUBSYS_LEAF);

/*
 * Clear and set LINK_STATE_* bits. IFF_UP follows dev_open(), IFF_RUNNING
 * "up with a carrier" (Linux dev_get_flags()).
 */
static void dev_update_state(struct net_device *dev, unsigned long clear,
			     unsigned long set)
{
	unsigned long irq = ir0_spin_lock_irqsave(&link_lock);

	dev->state = (dev->state & ~clear) | set;
	dev->flags &= ~(IFF_UP | IFF_RUNNING);
	if (netif_running(dev))
	{
		dev->flags |= IFF_UP;
		if (netif_carrier_ok(dev))
			dev->flags |= IFF_RUNNING;
	}
	ir0_spin_unlock_irqrestore(&link_lock, irq);
}

void netif_carrier_on(struct net_device *dev)
{
	dev_update_state(dev, LINK_STATE_NOCARRIER, 0);
}

void netif_carrier_off(struct net_device *dev)
{
	dev_update_state(dev, 0, LINK_STATE_NOCARRIER);
}

bool netif_carrier_ok(const struct net_device *dev)
{
	return (dev->state & LINK_STATE_NOCARRIER) == 0;
}

int dev_get_iflink(struct net_device *dev)
{
	struct net_device *peer __free(dev_put) = NULL;

	if (!dev->netdev_ops->ndo_get_peer_dev)
		return dev->ifindex;
	peer = dev->netdev_ops->ndo_get_peer_dev(dev);
	return peer ? peer->ifindex : 0;
}

/*
 * RFC 2863 operstate, without a link watcher (Linux default_operstate()): a
 * link that waits for its other end is down for what is below it.
 */
int dev_get_operstate(struct net_device *dev)
{
	struct net_device *peer __free(dev_put) = NULL;

	if (!(dev->flags & IFF_UP))
		return IF_OPER_DOWN;
	if (dev->flags & IFF_LOOPBACK)
		return IF_OPER_UNKNOWN;
	if (netif_carrier_ok(dev))
		return IF_OPER_UP;
	if (dev->netdev_ops->ndo_get_peer_dev)
		peer = dev->netdev_ops->ndo_get_peer_dev(dev);
	return peer ? IF_OPER_LOWERLAYERDOWN : IF_OPER_DOWN;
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
	dev_update_state(dev, 0, LINK_STATE_START);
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
	dev_update_state(dev, LINK_STATE_START, 0);
	return 0;
}

/**
 * dev_change_flags - apply interface flags from SIOCSIFFLAGS
 *
 * IFF_UP opens or closes the device; the other bits a caller may change
 * are stored as given, and what the device is (IFF_LOOPBACK, IFF_RUNNING...)
 * stays (Linux __dev_change_flags()).
 */
int dev_change_flags(struct net_device *dev, unsigned int flags)
{
	const unsigned int settable = IFF_DEBUG | IFF_NOTRAILERS | IFF_NOARP |
				      IFF_PROMISC | IFF_ALLMULTI | IFF_MULTICAST;
	unsigned long irq;

	if (!dev)
		return -EINVAL;
	irq = ir0_spin_lock_irqsave(&link_lock);
	dev->flags = (flags & settable) | (dev->flags & ~settable);
	ir0_spin_unlock_irqrestore(&link_lock, irq);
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

void eth_random_addr(uint8_t *addr)
{
	get_random_bytes(addr, ETH_ALEN);
	addr[0] = (addr[0] & 0xfe) | 0x02;	/* unicast, locally administered */
}

/* ndo_set_mac_address for cards that filter nothing by address. */
int eth_mac_addr(struct net_device *dev, const uint8_t *addr)
{
	memcpy(dev->dev_addr, addr, ETH_ALEN);
	return 0;
}

/*
 * The passes stop, whoever goes on asking: interrupts are off. What the last
 * one may have missed is left to the net_rx thread (Linux napi_schedule() on
 * NAPI_STATE_MISSED, and ksoftirqd).
 */
void netif_poll(struct net_device *dev)
{
	unsigned long flags;
	int passes = 0;
	int seen = 1;
	int now;

	if (!dev->netdev_ops->ndo_poll_controller)
		return;
	flags = irq_save();
	if (atomic_add_return(1, &dev->polls) == 1)
	{
		for (;;)
		{
			if (passes++ < POLL_PASSES)
				dev->netdev_ops->ndo_poll_controller(dev);
			else
				/* Before the release: no request is between them. */
				atomic_set(&dev->poll_owed, 1);
			now = atomic_cmpxchg(&dev->polls, seen, 0);
			if (now == seen)
				break;
			seen = now;
		}
		if (passes > POLL_PASSES)
			net_rx_kick();
	}
	irq_restore(flags);
}

void net_poll_owed(void)
{
	struct net_device *dev;
	bool polled = false;

	for (dev = polled_devices; dev; dev = dev->next_polled)
	{
		if (atomic_cmpxchg(&dev->poll_owed, 1, 0) != 1)
			continue;
		netif_poll(dev);
		polled = true;
	}
	/* It can be owed again at once, and the thread would not sleep. */
	if (polled)
		(void)cond_resched();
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

	for (dev = polled_devices; dev; dev = dev->next_polled)
		netif_poll(dev);
	net_rx_drain();
}

bool net_stack_needs_poll(void)
{
	struct net_device *dev;

	for (dev = polled_devices; dev; dev = dev->next_polled)
	{
		if (dev->irq < 0)
			return true;
	}
	return false;
}

int net_stack_get_irq_line(void)
{
	struct net_device *dev;

	for (dev = polled_devices; dev; dev = dev->next_polled)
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

	for (dev = polled_devices; dev; dev = dev->next_polled)
	{
		if (dev->irq == (int)irq)
			return;
	}
	for (dev = polled_devices; dev; dev = dev->next_polled)
	{
		if (dev->irq < 0)
			netif_poll(dev);
	}
}

int net_dev_init(void)
{
	int ret = inet_net_init(&init_net);

	if (ret)
		return ret;
	rtnl_lock();
	ret = loopback_net_init(&init_net);
	if (!ret)
		ret = dev_open(init_net.loopback_dev);
	rtnl_unlock();
	veth_init();
	return ret;
}
