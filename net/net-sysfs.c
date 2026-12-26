/* SPDX-License-Identifier: GPL-3.0-only */
/**
 * IR0 Kernel — Core system software
 * Copyright (C) 2026  Iván Rodriguez
 *
 * File: net-sysfs.c
 * Description: /sys/class/net/<interface> (Linux net/core/net-sysfs.c):
 * the interface's attributes and its statistics directory.
 */

#include <ir0/device.h>
#include <ir0/errno.h>
#include <ir0/netdevice.h>
#include <stddef.h>
#include <string.h>

/* ARPHRD_ETHER and ARPHRD_LOOPBACK, as <linux/if_arp.h>. */
#define NET_TYPE_ETHER 1
#define NET_TYPE_LOOPBACK 772

struct stat_attribute
{
	struct attribute attr;
	size_t offset;			/* in struct net_device_stats */
};

static struct net_device *to_net_dev(struct kobject *kobj)
{
	return (struct net_device *)((char *)kobj - offsetof(struct net_device, dev.kobj));
}

static const char *operstate(struct net_device *dev)
{
	switch (dev_get_operstate(dev))
	{
	case IF_OPER_UP:
		return "up";
	case IF_OPER_LOWERLAYERDOWN:
		return "lowerlayerdown";
	case IF_OPER_DOWN:
		return "down";
	default:
		return "unknown";
	}
}

static ssize_t net_show(struct kobject *kobj, const struct attribute *attr, char *buf)
{
	struct net_device *dev = to_net_dev(kobj);
	const char *n = attr->name;
	const uint8_t *a = dev->dev_addr;

	if (!strcmp(n, "address") || !strcmp(n, "broadcast"))
	{
		static const uint8_t bcast[ETH_ALEN] = { 0xff, 0xff, 0xff, 0xff, 0xff, 0xff };
		static const uint8_t zero[ETH_ALEN];

		if (n[0] == 'b')
			a = dev->flags & IFF_LOOPBACK ? zero : bcast;
		return snprintf(buf, SYSFS_ATTR_SIZE, "%02x:%02x:%02x:%02x:%02x:%02x\n", a[0],
				a[1], a[2], a[3], a[4], a[5]);
	}
	if (!strcmp(n, "addr_len"))
		return snprintf(buf, SYSFS_ATTR_SIZE, "%d\n", ETH_ALEN);
	if (!strcmp(n, "carrier"))
		return snprintf(buf, SYSFS_ATTR_SIZE, "%d\n", netif_carrier_ok(dev) ? 1 : 0);
	if (!strcmp(n, "flags"))
		return snprintf(buf, SYSFS_ATTR_SIZE, "0x%x\n", dev->flags);
	if (!strcmp(n, "ifindex"))
		return snprintf(buf, SYSFS_ATTR_SIZE, "%d\n", dev->ifindex);
	if (!strcmp(n, "iflink"))
		return snprintf(buf, SYSFS_ATTR_SIZE, "%d\n", dev_get_iflink(dev));
	if (!strcmp(n, "mtu"))
		return snprintf(buf, SYSFS_ATTR_SIZE, "%u\n", dev->mtu);
	if (!strcmp(n, "operstate"))
		return snprintf(buf, SYSFS_ATTR_SIZE, "%s\n", operstate(dev));
	if (!strcmp(n, "tx_queue_len"))
		return snprintf(buf, SYSFS_ATTR_SIZE, "%d\n", 1000);
	if (!strcmp(n, "type"))
		return snprintf(buf, SYSFS_ATTR_SIZE, "%d\n",
				dev->flags & IFF_LOOPBACK ? NET_TYPE_LOOPBACK : NET_TYPE_ETHER);
	return -EIO;
}

#define NET_ATTR(_name) \
	static const struct attribute net_attr_##_name = { .name = #_name, .mode = 0444, .show = net_show }

NET_ATTR(addr_len);
NET_ATTR(address);
NET_ATTR(broadcast);
NET_ATTR(carrier);
NET_ATTR(flags);
NET_ATTR(ifindex);
NET_ATTR(iflink);
NET_ATTR(mtu);
NET_ATTR(operstate);
NET_ATTR(tx_queue_len);
NET_ATTR(type);

static const struct attribute *const net_attrs[] = {
	&net_attr_addr_len, &net_attr_address, &net_attr_broadcast, &net_attr_carrier,
	&net_attr_flags, &net_attr_ifindex, &net_attr_iflink, &net_attr_mtu,
	&net_attr_operstate, &net_attr_tx_queue_len, &net_attr_type, NULL,
};

static ssize_t stat_show(struct kobject *kobj, const struct attribute *attr, char *buf)
{
	const struct net_device *dev = to_net_dev(kobj);
	size_t offset = ((const struct stat_attribute *)attr)->offset;

	return snprintf(buf, SYSFS_ATTR_SIZE, "%llu\n",
			(unsigned long long)*(const uint64_t *)((const char *)&dev->stats + offset));
}

#define STAT_ATTR(_field)                                                                  \
	static const struct stat_attribute stat_attr_##_field = {                          \
		.attr = { .name = #_field, .mode = 0444, .show = stat_show },              \
		.offset = offsetof(struct net_device_stats, _field),                       \
	}

STAT_ATTR(rx_packets);
STAT_ATTR(tx_packets);
STAT_ATTR(rx_bytes);
STAT_ATTR(tx_bytes);
STAT_ATTR(rx_errors);
STAT_ATTR(tx_errors);
STAT_ATTR(rx_dropped);
STAT_ATTR(tx_dropped);
STAT_ATTR(rx_fifo_errors);
STAT_ATTR(multicast);

static const struct attribute *const stat_attrs[] = {
	&stat_attr_rx_packets.attr, &stat_attr_tx_packets.attr, &stat_attr_rx_bytes.attr,
	&stat_attr_tx_bytes.attr, &stat_attr_rx_errors.attr, &stat_attr_tx_errors.attr,
	&stat_attr_rx_dropped.attr, &stat_attr_tx_dropped.attr, &stat_attr_rx_fifo_errors.attr,
	&stat_attr_multicast.attr, NULL,
};

static const struct attribute_group net_group = { .attrs = net_attrs };
static const struct attribute_group stat_group = { .name = "statistics", .attrs = stat_attrs };
static const struct attribute_group *const net_groups[] = { &net_group, &stat_group, NULL };

static ssize_t net_uevent(struct device *d, char *buf, size_t size)
{
	struct net_device *dev = (struct net_device *)((char *)d - offsetof(struct net_device, dev));

	return snprintf(buf, size, "INTERFACE=%s\nIFINDEX=%d\n", dev->name, dev->ifindex);
}

static struct net *net_namespace(const struct device *d)
{
	return ((const struct net_device *)((const char *)d - offsetof(struct net_device, dev)))->net;
}

static struct class net_class = {
	.name = "net", .dev_uevent = net_uevent, .namespace = net_namespace,
};

int netdev_register_kobject(struct net_device *dev)
{
	dev->dev.init_name = dev->name;
	dev->dev.class = &net_class;
	dev->dev.groups = net_groups;
	return device_register(&dev->dev);
}

void netdev_unregister_kobject(struct net_device *dev)
{
	device_unregister(&dev->dev);
}

int netdev_rename_kobject(struct net_device *dev)
{
	return device_rename(&dev->dev, dev->name);
}
