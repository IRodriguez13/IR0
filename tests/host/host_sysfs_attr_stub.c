/**
 * IR0 Kernel — Core system software
 * Copyright (C) 2026  Iván Rodriguez
 *
 * File: host_sysfs_attr_stub.c
 * Description: Host stand-ins for the /sys attribute readers and writers
 *              the sysfs file_system_type calls. Two CPUs. Hostname is mutable.
 */

/* SPDX-License-Identifier: GPL-3.0-only */

#include <fs/sysfs_internal.h>
#include <ir0/clock.h>
#include <ir0/errno.h>
#include <ir0/fsnotify.h>
#include <ir0/inode.h>
#include <ir0/net_namespace.h>
#include <ir0/netdevice.h>
#include <ir0/partition.h>
#include <ir0/power_manag.h>
#include <ir0/rtnetlink.h>
#include <string.h>

#include "../../fs/vfs_internal.h"
#include "../../net/net_internal.h"

static char host_hostname[64] = "unix";
static uint32_t host_sys_max_processes = 1024;





/* The device events go nowhere on the host. */
void netlink_broadcast(const struct net *net, int protocol, unsigned int group,
		       const uint8_t *msg, size_t len)
{
	(void)net;
	(void)protocol;
	(void)group;
	(void)msg;
	(void)len;
}

uint32_t sys_kernel_max_processes_limit(void)
{
	return host_sys_max_processes;
}

int sys_kernel_hostname_read_reg(char *buf, size_t count)
{
	int len;

	if (!buf || count == 0)
		return -EINVAL;
	len = snprintf(buf, count, "%s\n", host_hostname);
	if (len < 0)
		return -EIO;
	if (len >= (int)count)
		return (int)(count - 1);
	return len;
}

int sys_kernel_hostname_write_reg(const char *buf, size_t count)
{
	size_t n;

	if (!buf || count == 0)
		return 0;
	n = count < sizeof(host_hostname) - 1 ? count : sizeof(host_hostname) - 1;
	memcpy(host_hostname, buf, n);
	host_hostname[n] = '\0';
	while (n > 0 && (host_hostname[n - 1] == '\n' ||
			 host_hostname[n - 1] == '\r' ||
			 host_hostname[n - 1] == ' ' ||
			 host_hostname[n - 1] == '\t'))
	{
		n--;
		host_hostname[n] = '\0';
	}
	if (n == 0)
		return -EINVAL;
	return (int)count;
}

int sys_kernel_version_read_reg(char *buf, size_t count)
{
	int len;

	if (!buf || count == 0)
		return -EINVAL;
	len = snprintf(buf, count, "ir0-test\n");
	if (len < 0 || len >= (int)count)
		return -EIO;
	return len;
}


int sys_kernel_max_processes_write_reg(const char *buf, size_t count)
{
	(void)buf;
	(void)count;
	return -EINVAL;
}

int sys_kernel_panic_write_reg(const char *buf, size_t count)
{
	(void)buf;
	(void)count;
	return 0;
}

void kernel_system_shutdown(enum ir0_system_action action)
{
	(void)action;
	for (;;)
		;
}

#define SYSFS_EMPTY_READ(fn)                                   \
	int fn(char *buf, size_t count)                        \
	{                                                      \
		if (!buf || count == 0)                        \
			return -EINVAL;                       \
		buf[0] = '\0';                                 \
		return 0;                                      \
	}

SYSFS_EMPTY_READ(sys_kernel_osrelease_read_reg)
SYSFS_EMPTY_READ(sys_kernel_build_read_reg)
SYSFS_EMPTY_READ(sys_kernel_features_read_reg)
SYSFS_EMPTY_READ(sys_kernel_mm_read_reg)
SYSFS_EMPTY_READ(sys_kernel_max_processes_read_reg)
SYSFS_EMPTY_READ(sys_kernel_panic_read_reg)
SYSFS_EMPTY_READ(sys_firmware_ir0_protocol_read_reg)
SYSFS_EMPTY_READ(sys_firmware_ir0_bootloader_read_reg)
SYSFS_EMPTY_READ(sys_firmware_ir0_cmdline_read_reg)
SYSFS_EMPTY_READ(sys_firmware_ir0_memory_map_read_reg)
SYSFS_EMPTY_READ(sys_firmware_ir0_framebuffer_read_reg)
SYSFS_EMPTY_READ(sys_firmware_ir0_acpi_rsdp_read_reg)
SYSFS_EMPTY_READ(sys_firmware_ir0_dtb_read_reg)
SYSFS_EMPTY_READ(sys_firmware_ir0_boot_detail_read_reg)
SYSFS_EMPTY_READ(sys_console_mode_read_reg)



/* No firmware tables on the host. */
int dmi_init(void)
{
	return 0;
}

/* No device tree on the host. */
int of_init(void)
{
	return 0;
}

/* No disk on the host has a partition table. */
int read_partition_table(uint8_t disk_id)
{
	(void)disk_id;
	return -1;
}

int partition_nth_on_disk(uint8_t disk_id, unsigned ordinal, partition_info_t *info)
{
	(void)disk_id;
	(void)ordinal;
	(void)info;
	return -1;
}

/* Block I/O times: the host suite has no clock. */
uint64_t clock_get_uptime_milliseconds(void)
{
	return 0;
}

/* No loopback interface on the host. */
int loopback_net_init(struct net *net)
{
	(void)net;
	return 0;
}

/* One network namespace, and no inet stack over its devices. */
struct net init_net;

struct net *current_net(void)
{
	return &init_net;
}

void get_net(struct net *net)
{
	(void)net;
}

struct net *maybe_get_net(struct net *net)
{
	return net;
}

void put_net(struct net *net)
{
	(void)net;
}

void veth_init(void)
{
}

void get_random_bytes(void *buf, size_t len)
{
	memset(buf, 0x5a, len);
}

int inet_net_init(struct net *net)
{
	(void)net;
	return 0;
}

void inetdev_destroy(struct net_device *dev)
{
	(void)dev;
}

void netdev_set_net(struct net_device *dev, struct net *net)
{
	dev->net = net;
}

void rtmsg_ifinfo(int type, struct net_device *dev)
{
	(void)type;
	(void)dev;
}

/* sysfs is mounted nowhere. */
struct vfs_mount *vfs_find_mount(const char *path)
{
	(void)path;
	return NULL;
}

void mntput(struct vfs_mount *m)
{
	(void)m;
}

/* No inet stack on the host: nothing to address when a device comes up. */
void inetdev_up(struct net_device *dev)
{
	(void)dev;
}

/* Host sysfs tests do not link inotify; sysfs_notify() still wakes poll. */
void fsnotify_change(const char *path, struct inode *inode, uint32_t event)
{
	(void)path;
	(void)inode;
	(void)event;
}

