/**
 * IR0 Kernel — Core system software
 * Copyright (C) 2026  Iván Rodriguez
 *
 * This file is part of the IR0 Operating System.
 * Distributed under the terms of the GNU General Public License v3.0.
 * See the LICENSE file in the project root for full license information.
 *
 * File: test_debug_contracts.c
 * Description: Contract tests for proc/sys/dev endpoints.
 */

/* SPDX-License-Identifier: GPL-3.0-only */

#include <tests/ktest/ktest_harness.h>
#include <tests/ktest/ktest_decl.h>
#include <kernel/entry/syscalls.h>
#include "../../drivers/storage/partition.h"
#include "../../fs/devfs_internal.h"
#include "../../fs/tmpfs/tmpfs.h"
#include "../../net/ip.h"
#include <config.h>
#include <linux/fs.h>
#include <ir0/acpi_pm.h>
#include <ir0/acpi_rsdp.h>
#include <ir0/io.h>
#include <ir0/blockdev.h>
#include <ir0/buffer.h>
#include <ir0/socket.h>
#include <ir0/usb_host.h>
#include <net/socket_syscalls.h>
#include <fs/io_syscalls.h>
#include <ir0/boot_memory.h>
#include <ir0/errno.h>
#include <ir0/fcntl.h>
#include <ir0/file.h>
#include <ir0/net.h>
#include <ir0/net_namespace.h>
#include <ir0/netdevice.h>
#include <ir0/process_limits.h>
#include <ir0/stat.h>
#include <ir0/statfs.h>
#include <ir0/strerror.h>
#include <ir0/vfs.h>
#include <ir0/sysfs.h>
#include <ir0/boot_firmware_sysfs.h>
#include <string.h>

static int count_tabs(const char *line)
{
	int tabs = 0;

	if (!line)
		return 0;
	while (*line && *line != '\n')
	{
		if (*line == '\t')
			tabs++;
		line++;
	}
	return tabs;
}

void ktest_errno_string_contract(void)
{
	KTEST_BEGIN("errno_string_contract");

	KASSERT_EQ(strcmp(strerror(EINVAL), "Invalid argument"), 0);
	KASSERT_EQ(strcmp(strerror(0), "Unknown error"), 0);
	KASSERT_EQ(strcmp(strerror(-EINVAL), "Unknown error"), 0);
	KASSERT_EQ(strcmp(strerror(ERRNO_MAX + 1), "Unknown error"), 0);

	KTEST_END();
}

static int contains_text(const char *haystack, const char *needle)
{
	if (!haystack || !needle || !needle[0])
		return 0;
	const char *p = haystack;
	size_t nlen = strlen(needle);
	while (*p)
	{
		size_t i = 0;
		while (p[i] && i < nlen && p[i] == needle[i])
			i++;
		if (i == nlen)
			return 1;
		p++;
	}
	return 0;
}

static void ktest_ensure_mountpoint_dir(const char *path)
{
	stat_t st;
	int mk;

	if (vfs_stat(path, &st) == 0 && !S_ISDIR(st.st_mode))
		(void)vfs_unlink(path);

	mk = vfs_mkdir(path, 0755);
	KASSERT(mk == 0 || mk == -EEXIST);
	if (mk == -EEXIST)
	{
		KASSERT(vfs_stat(path, &st) == 0);
		KASSERT(S_ISDIR(st.st_mode));
	}
}

void ktest_proc_blockdevices_contract(void)
{
	KTEST_BEGIN("proc_blockdevices_contract");

	int64_t fd = sys_open("/proc/blockdevices", O_RDONLY, 0);
	KASSERT_GT(fd, 0);

	char buf[512];
	memset(buf, 0, sizeof(buf));
	int64_t n = sys_read((int)fd, buf, sizeof(buf) - 1);
	sys_close((int)fd);
	KASSERT_GT(n, 0);

	const char *line = buf;
	while (*line == '\n')
		line++;
	if (*line != '\0')
	{
		/* type, name, maj, min, sectors, size_human, model, serial => 7 tabs */
		KASSERT_GE(count_tabs(line), 7);
	}

	KTEST_END();
}

void ktest_proc_cpuinfo_contract(void)
{
	KTEST_BEGIN("proc_cpuinfo_contract");

	int64_t fd = sys_open("/proc/cpuinfo", O_RDONLY, 0);
	KASSERT_GT(fd, 0);

	char buf[1024];
	memset(buf, 0, sizeof(buf));
	int64_t n = sys_read((int)fd, buf, sizeof(buf) - 1);
	sys_close((int)fd);
	KASSERT_GT(n, 0);
	KASSERT(contains_text(buf, "vendor_id\t"));
	KASSERT(contains_text(buf, "model name\t"));

	KTEST_END();
}

void ktest_proc_version_contract(void)
{
	KTEST_BEGIN("proc_version_contract");

	int64_t fd = sys_open("/proc/version", O_RDONLY, 0);
	KASSERT_GT(fd, 0);

	char buf[256];
	memset(buf, 0, sizeof(buf));
	int64_t n = sys_read((int)fd, buf, sizeof(buf) - 1);
	sys_close((int)fd);
	KASSERT_GT(n, 0);
	KASSERT(buf[0] != '\0');
	/* Human-readable banner (not a fixed tab-separated schema). */
	KASSERT(contains_text(buf, "IR0") || contains_text(buf, "Linux"));
	KASSERT(contains_text(buf, "#"));

	KTEST_END();
}

void ktest_proc_uptime_contract(void)
{
	KTEST_BEGIN("proc_uptime_contract");

	int64_t fd = sys_open("/proc/uptime", O_RDONLY, 0);
	KASSERT_GT(fd, 0);

	char buf[64];
	memset(buf, 0, sizeof(buf));
	int64_t n = sys_read((int)fd, buf, sizeof(buf) - 1);
	sys_close((int)fd);
	KASSERT_GT(n, 0);
	KASSERT(buf[0] >= '0' && buf[0] <= '9');

	KTEST_END();
}

void ktest_sysfs_hostname_contract(void)
{
	KTEST_BEGIN("sysfs_hostname_contract");

	int64_t fd = sys_open("/sys/kernel/hostname", O_RDONLY, 0);
	KASSERT_GT(fd, 0);

	char buf[128];
	memset(buf, 0, sizeof(buf));
	int64_t n = sys_read((int)fd, buf, sizeof(buf) - 1);
	sys_close((int)fd);
	KASSERT_GT(n, 0);
	KASSERT(buf[0] != '\0');

	KTEST_END();
}

void ktest_sysfs_firmware_ir0_contract(void)
{
	const struct ir0_boot_snapshot *boot;
	char pbuf[128];
	char lbuf[512];
	char dbuf[1536];

	KTEST_BEGIN("sysfs_firmware_ir0_contract");

	ir0_boot_firmware_sysfs_init();
	boot = boot_memory_snapshot();
	KASSERT(boot != NULL);

	/* Every ISA entry hands a typed protocol; none boots as unknown. */
	KASSERT_GT(sys_firmware_ir0_protocol_read_reg(pbuf, sizeof(pbuf)), 0);
	KASSERT(strcmp(pbuf, "multiboot1\n") == 0 ||
		strcmp(pbuf, "fdt\n") == 0 || strcmp(pbuf, "hosted\n") == 0);

	KASSERT_GT(sys_firmware_ir0_memory_map_read_reg(pbuf, sizeof(pbuf)), 0);
	KASSERT(strcmp(pbuf, "firmware\n") == 0 ||
		strcmp(pbuf, "firmware-size\n") == 0 ||
		strcmp(pbuf, "builtin\n") == 0);

	/* The cmdline node mirrors the snapshot cmdline the kernel parsed. */
	KASSERT_GT(sys_firmware_ir0_cmdline_read_reg(lbuf, sizeof(lbuf)), 0);
	KASSERT(strncmp(lbuf, boot_memory_cmdline(),
			strlen(boot_memory_cmdline())) == 0);
	KASSERT(lbuf[strlen(boot_memory_cmdline())] == '\n');

	KASSERT_GT(sys_firmware_ir0_acpi_rsdp_read_reg(pbuf, sizeof(pbuf)), 0);
	KASSERT(boot->acpi_rsdp != 0 ? contains_text(pbuf, "0x") :
		strcmp(pbuf, "unavailable\n") == 0);
	KASSERT_GT(sys_firmware_ir0_dtb_read_reg(lbuf, sizeof(lbuf)), 0);
	KASSERT(boot->dtb.size != 0 ? contains_text(lbuf, "addr=0x") :
		strcmp(lbuf, "unavailable\n") == 0);

	KASSERT_GT(sys_firmware_ir0_framebuffer_read_reg(lbuf, sizeof(lbuf)), 0);
	if (boot->framebuffer.width != 0)
		KASSERT(contains_text(lbuf, "width="));

	KASSERT_GT(sys_firmware_ir0_boot_detail_read_reg(dbuf, sizeof(dbuf)), 0);
	KASSERT(contains_text(dbuf, "multiboot_valid") ||
		contains_text(dbuf, "fdt_valid") ||
		contains_text(dbuf, "hosted_ram_bytes"));

	KTEST_END();
}

/*
 * ACPI consumers take the RSDP from the boot snapshot instead of scanning
 * firmware memory: when the snapshot carries one it must be a valid RSDP,
 * and ACPI power management can only come up from it.
 */
void ktest_boot_snapshot_acpi_rsdp_contract(void)
{
	const struct ir0_boot_snapshot *snapshot;
	const struct acpi_rsdp *rsdp;

	KTEST_BEGIN("boot_snapshot_acpi_rsdp_contract");

	snapshot = boot_memory_snapshot();
	KASSERT(snapshot != NULL);
	if (snapshot->acpi_rsdp != 0)
	{
		rsdp = ioremap((uintptr_t)snapshot->acpi_rsdp, sizeof(*rsdp));
		KASSERT(rsdp && acpi_rsdp_valid(rsdp));
	}
	if (ir0_acpi_pm_init() == 0)
		KASSERT(snapshot->acpi_rsdp != 0);

	KTEST_END();
}

void ktest_sysfs_max_processes_contract(void)
{
	const char *path = "/sys/kernel/max_processes";
	uint32_t original;
	char restore[16];
	int64_t fd;

	KTEST_BEGIN("sysfs_max_processes_contract");
	original = process_limit_get();

	fd = sys_open(path, O_RDWR, 0);
	KASSERT_GT(fd, 0);
	KASSERT_EQ(sys_write((int)fd, "2048\n", 5), 5);
	sys_close((int)fd);
	KASSERT_EQ(process_limit_get(), 2048U);

	/* This wrapped to 1024 in the old uint32_t decimal parser. */
	fd = sys_open(path, O_RDWR, 0);
	KASSERT_GT(fd, 0);
	KASSERT_EQ(sys_write((int)fd, "4294968320\n", 11), -EINVAL);
	sys_close((int)fd);
	KASSERT_EQ(process_limit_get(), 2048U);

	snprintf(restore, sizeof(restore), "%u\n", original);
	fd = sys_open(path, O_RDWR, 0);
	KASSERT_GT(fd, 0);
	KASSERT_EQ(sys_write((int)fd, restore, strlen(restore)),
		  (int64_t)strlen(restore));
	sys_close((int)fd);

	KTEST_END();
}

#if CONFIG_ENABLE_NETWORKING
static int ktest_netdev_xmit(struct net_device *dev, const void *frame,
			     size_t len)
{
	(void)dev;
	(void)frame;
	(void)len;
	return 0;
}

static const struct net_device_ops ktest_netdev_ops = {
	.ndo_start_xmit = ktest_netdev_xmit,
};
#endif

#if CONFIG_ENABLE_NETWORKING
/* Count the routes to @ctx's destination. */
static int ktest_route_count(const struct ip_route_info *r, void *ctx)
{
	ip4_addr_t *want = ctx;

	if (r->dest == want[0] && r->mask == want[1])
		want[2]++;
	return 0;
}
#endif

/*
 * SIOCADDRT/SIOCDELRT's table: a route by lo is listed, the same prefix
 * and metric twice is EEXIST, another metric is a second route, and a
 * second delete is ESRCH. The addresses are of 198.18.0.0/15, which is
 * for tests (RFC 2544); which route wins is net/fib.rs's host test.
 */
void ktest_ip_route_table(void)
{
	KTEST_BEGIN("ip_route_table");
#if CONFIG_ENABLE_NETWORKING
	struct net_device *lo = dev_get_by_name(&init_net, "lo");
	struct ip_route_info r = { htonl(0xC6120500U), htonl(0xFFFFFF00U), 0, 0, 0 };
	ip4_addr_t want[3] = { r.dest, r.mask, 0 };

	KASSERT(lo != NULL);
	r.ifindex = lo ? lo->ifindex : 0;
	KASSERT_EQ(ip_route_add(&init_net, &r), 0);
	KASSERT_EQ(ip_route_add(&init_net, &r), -EEXIST);
	r.metric = 5;
	KASSERT_EQ(ip_route_add(&init_net, &r), 0);
	(void)ip_route_walk(&init_net, ktest_route_count, want);
	KASSERT_EQ(want[2], 2);
	KASSERT_EQ(ip_route_del(&init_net, &r), 0);
	r.metric = 0;
	KASSERT_EQ(ip_route_del(&init_net, &r), 0);
	KASSERT_EQ(ip_route_del(&init_net, &r), -ESRCH);
	dev_put(lo);
#endif
	KTEST_END();
}

void ktest_proc_netinfo_contract(void)
{
	KTEST_BEGIN("proc_netinfo_contract");

	int64_t fd = sys_open("/proc/netinfo", O_RDONLY, 0);
#if CONFIG_ENABLE_NETWORKING
	struct net_device *fake = alloc_etherdev(0);
	char buf[256];
	int64_t n;
	const char *line;
	int found = 0;
	static const char expected[] =
		"ktest0\t1500\tUP,RUNNING,BROADCAST\t02:00:00:00:00:01";

	/*
	 * /proc/netinfo is registered even when no NIC is present, so an
	 * empty read proves nothing.  Register a fake device (unregistered
	 * before returning) and require its exact tab-separated row.
	 */
	KASSERT(fake != NULL);
	if (!fake)
	{
		if (fd > 0)
			sys_close((int)fd);
		KTEST_END();
		return;
	}
	fake->name = "ktest0";
	fake->dev_addr[0] = 0x02;
	fake->dev_addr[5] = 0x01;
	fake->netdev_ops = &ktest_netdev_ops;

	KASSERT_EQ(register_netdev(fake), 0);
	KASSERT_EQ(dev_open(fake), 0);
	KASSERT_GT(fd, 0);
	if (fd > 0)
	{
		memset(buf, 0, sizeof(buf));
		n = sys_read((int)fd, buf, sizeof(buf) - 1);
		sys_close((int)fd);
		KASSERT_GT(n, 0);
		KASSERT(n < (int64_t)sizeof(buf));

		line = buf;
		while (*line)
		{
			const char *nl = strchr(line, '\n');

			if (!nl)
				break;
			if ((size_t)(nl - line) == sizeof(expected) - 1 &&
			    strncmp(line, expected, sizeof(expected) - 1) == 0)
			{
				found = 1;
				break;
			}
			line = nl + 1;
		}
		KASSERT(found);
	}
	unregister_netdev(fake);
	free_netdev(fake);

	/* The row must disappear once the device is gone. */
	fd = sys_open("/proc/netinfo", O_RDONLY, 0);
	KASSERT_GT(fd, 0);
	if (fd > 0)
	{
		memset(buf, 0, sizeof(buf));
		n = sys_read((int)fd, buf, sizeof(buf) - 1);
		sys_close((int)fd);
		KASSERT_GE(n, 0);
		KASSERT(!contains_text(buf, "ktest0"));
	}
#else
	/*
	 * The node is registered unconditionally; without networking the
	 * reader returns an empty file rather than making open() fail.
	 */
	KASSERT_GT(fd, 0);
	if (fd > 0)
	{
		char buf[64];
		int64_t n;

		memset(buf, 0, sizeof(buf));
		n = sys_read((int)fd, buf, sizeof(buf) - 1);
		sys_close((int)fd);
		KASSERT_EQ(n, 0);
	}
#endif

	KTEST_END();
}

/*
 * /proc/filesystems lists the registered filesystem types, in registration
 * order, "nodev" unless the type mounts a block device (Linux
 * FS_REQUIRES_DEV). With setup/defconfig that is proc, then the order of
 * scripts/make/fs.mk; devfs is not a registered type. heartfs, sysfs and
 * cgroup2 and mqueue register after 9p.
 */
void ktest_proc_filesystems_contract(void)
{
	static const char expected[] =
		"nodev\tproc\n"
		"nodev\ttmpfs\n"
		"nodev\tramfs\n"
		"nodev\tdevtmpfs\n"
		"nodev\tdevpts\n"
		"\tminix\n"
		"nodev\tsimplefs\n"
		"\tfat16\n"
		"\text2\n"
		"nodev\t9p\n"
		"nodev\theartfs\n"
		"nodev\tsysfs\n"
		"nodev\tcgroup2\n"
		"nodev\tmqueue\n";
	char buf[512];
	char *line;
	int64_t fd;
	int64_t n;

	KTEST_BEGIN("proc_filesystems_contract");

	memset(buf, 0, sizeof(buf));
	fd = sys_open("/proc/filesystems", O_RDONLY, 0);
	KASSERT_GE(fd, 0);
	n = sys_read((int)fd, buf, sizeof(buf) - 1);
	sys_close((int)fd);
	KASSERT_GT(n, 0);

	/* One log line per entry, for before/after comparisons. */
	line = buf;
	while (*line)
	{
		char *end = strchr(line, '\n');

		if (end)
			*end = '\0';
		klog_info_fmt("KTEST", "FILESYSTEMS|%s", line);
		if (!end)
			break;
		*end = '\n';
		line = end + 1;
	}

	KASSERT(strcmp(buf, expected) == 0);

	KTEST_END();
}

void ktest_mount_proc_contract(void)
{
	KTEST_BEGIN("mount_proc_contract");

	int64_t fd = sys_open("/proc/mounts", O_RDONLY, 0);
	KASSERT_GT(fd, 0);

	char buf[512];
	memset(buf, 0, sizeof(buf));
	int64_t n = sys_read((int)fd, buf, sizeof(buf) - 1);
	sys_close((int)fd);
	KASSERT_GT(n, 0);
	KASSERT(contains_text(buf, " / "));

	KTEST_END();
}

void ktest_mount_tmpfs_contract(void)
{
	KTEST_BEGIN("mount_tmpfs_contract");

	ktest_ensure_mountpoint_dir("/mntkt");

	int64_t ret = sys_mount("none", "/mntkt", "tmpfs", 0, NULL);
	if (ret == -EBUSY)
	{
		(void)sys_umount("/mntkt", 0);
		ret = sys_mount("none", "/mntkt", "tmpfs", 0, NULL);
	}
	KASSERT_EQ(ret, 0);

	struct ir0_statfs empty_fs;
	memset(&empty_fs, 0, sizeof(empty_fs));
	KASSERT_EQ(vfs_statfs("/mntkt", &empty_fs), 0);
	KASSERT_EQ(empty_fs.f_type, IR0_TMPFS_MAGIC);
	KASSERT(empty_fs.f_blocks > 0);

	char long_tmpfs_name[sizeof("/mntkt/") + 256];
	memcpy(long_tmpfs_name, "/mntkt/", sizeof("/mntkt/") - 1);
	memset(long_tmpfs_name + sizeof("/mntkt/") - 1, 'x', 256);
	long_tmpfs_name[sizeof(long_tmpfs_name) - 1] = '\0';
	KASSERT_EQ(tmpfs_create_file(long_tmpfs_name, 0644), -ENAMETOOLONG);

	int64_t dup = sys_mount("none", "/mntkt", "tmpfs", 0, NULL);
	KASSERT(dup < 0);

	int64_t bad = sys_mount("none", "/mntkt", "badfs", 0, NULL);
	KASSERT(bad < 0);

	int64_t file_fd = sys_open("/mntkt/mount_probe.txt",
				   KTEST_O_CREAT | KTEST_O_RDWR | KTEST_O_TRUNC, 0644);
	KASSERT_GT(file_fd, 0);
	const char *msg = "tmpfs-mount-ok";
	int64_t w = sys_write((int)file_fd, msg, strlen(msg));
	KASSERT_EQ(w, (int64_t)strlen(msg));
	sys_close((int)file_fd);
	size_t backend_count = 123;
	char backend_byte = 0;
	KASSERT_EQ(tmpfs_read_file("/mntkt/mount_probe.txt", &backend_byte, 1,
				    &backend_count, (off_t)-1), -EINVAL);
	KASSERT_EQ(backend_count, (size_t)0);
	backend_count = 123;
	KASSERT_EQ(tmpfs_write_file("/mntkt/mount_probe.txt", &backend_byte, 0,
				     &backend_count, 4096), 0);
	KASSERT_EQ(backend_count, (size_t)0);

	struct ir0_statfs written_fs;
	memset(&written_fs, 0, sizeof(written_fs));
	KASSERT_EQ(vfs_statfs("/mntkt/mount_probe.txt", &written_fs), 0);
	KASSERT_EQ(written_fs.f_bfree + 1, empty_fs.f_bfree);

	/* The file must survive the close and read back from the mounted fs. */
	file_fd = sys_open("/mntkt/mount_probe.txt", O_RDONLY, 0);
	KASSERT_GT(file_fd, 0);
	char readback[64];
	memset(readback, 0, sizeof(readback));
	int64_t r = sys_read((int)file_fd, readback, sizeof(readback) - 1);
	sys_close((int)file_fd);
	KASSERT_EQ(r, (int64_t)strlen(msg));
	KASSERT(strcmp(readback, msg) == 0);

	/* Hardlinks share one inode and survive removal of either directory entry. */
	KASSERT_EQ(sys_link("/mntkt/mount_probe.txt", "/mntkt/mount_alias.txt"), 0);
	stat_t original_st;
	stat_t alias_st;
	KASSERT_EQ(vfs_stat("/mntkt/mount_probe.txt", &original_st), 0);
	KASSERT_EQ(vfs_stat("/mntkt/mount_alias.txt", &alias_st), 0);
	KASSERT_EQ(original_st.st_ino, alias_st.st_ino);
	KASSERT_EQ(original_st.st_nlink, (nlink_t)2);
	KASSERT_EQ(alias_st.st_nlink, (nlink_t)2);
	struct ir0_statfs linked_fs;
	memset(&linked_fs, 0, sizeof(linked_fs));
	KASSERT_EQ(vfs_statfs("/mntkt/mount_alias.txt", &linked_fs), 0);
	/* Linux shmem_link(): every name, links included, takes an inode. */
	KASSERT_EQ(linked_fs.f_ffree + 1, written_fs.f_ffree);
	KASSERT_EQ(linked_fs.f_bfree, written_fs.f_bfree);
	int64_t alias_fd = sys_open("/mntkt/mount_alias.txt", KTEST_O_RDWR, 0);
	KASSERT_GT(alias_fd, 0);
	KASSERT_EQ(sys_write((int)alias_fd, "alias", 5), 5);
	sys_close((int)alias_fd);
	file_fd = sys_open("/mntkt/mount_probe.txt", O_RDONLY, 0);
	KASSERT_GT(file_fd, 0);
	memset(readback, 0, sizeof(readback));
	KASSERT_EQ(sys_read((int)file_fd, readback, 5), 5);
	sys_close((int)file_fd);
	KASSERT(memcmp(readback, "alias", 5) == 0);
	KASSERT_EQ(tmpfs_chmod("/mntkt/mount_alias.txt", 0600), 0);
	KASSERT_EQ(vfs_stat("/mntkt/mount_probe.txt", &original_st), 0);
	KASSERT_EQ(original_st.st_mode & (mode_t)0777, (mode_t)0600);
	KASSERT_EQ(sys_truncate("/mntkt/mount_alias.txt", 5), 0);
	KASSERT_EQ(vfs_stat("/mntkt/mount_probe.txt", &original_st), 0);
	KASSERT_EQ(original_st.st_size, 5);
	KASSERT_EQ(sys_unlink("/mntkt/mount_probe.txt"), 0);
	KASSERT(vfs_stat("/mntkt/mount_probe.txt", &original_st) < 0);
	KASSERT_EQ(vfs_stat("/mntkt/mount_alias.txt", &alias_st), 0);
	KASSERT_EQ(alias_st.st_nlink, (nlink_t)1);

	KASSERT_EQ(sys_truncate("/mntkt/mount_alias.txt", 0), 0);
	struct ir0_statfs truncated_fs;
	memset(&truncated_fs, 0, sizeof(truncated_fs));
	KASSERT_EQ(vfs_statfs("/mntkt/mount_alias.txt", &truncated_fs), 0);
	KASSERT_EQ(truncated_fs.f_bfree, empty_fs.f_bfree);

	char mounts[1024];
	memset(mounts, 0, sizeof(mounts));
	int64_t mfd = sys_open("/proc/mounts", O_RDONLY, 0);
	KASSERT_GT(mfd, 0);
	int64_t rn = sys_read((int)mfd, mounts, sizeof(mounts) - 1);
	sys_close((int)mfd);
	KASSERT_GT(rn, 0);
	KASSERT(contains_text(mounts, "/mntkt tmpfs"));

	KTEST_END();
}

void ktest_mount_multi_fs_contract(void)
{
	KTEST_BEGIN("mount_multi_fs_contract");

	ktest_ensure_mountpoint_dir("/mnt");
	ktest_ensure_mountpoint_dir("/mnt/simple");
	ktest_ensure_mountpoint_dir("/mnt/fat");

	int64_t ms = sys_mount("/dev/simple0", "/mnt/simple", "simplefs", 0, NULL);
	KASSERT(ms == 0 || ms == -EBUSY);
	const char *fat_src = ktest_fat16_source();
	KASSERT(fat_src != NULL);
	int64_t mf = sys_mount(fat_src, "/mnt/fat", "fat16", 0, NULL);
	KASSERT(mf == 0 || mf == -EBUSY);

	int64_t sfd = sys_open("/mnt/simple/s1.txt",
			       KTEST_O_CREAT | KTEST_O_RDWR | KTEST_O_TRUNC, 0644);
	KASSERT_GT(sfd, 0);
	const char *smsg = "simplefs-ok";
	int64_t sw = sys_write((int)sfd, smsg, strlen(smsg));
	KASSERT_EQ(sw, (int64_t)strlen(smsg));
	sys_close((int)sfd);

	int64_t ffd = sys_open("/mnt/fat/MULTI.TXT",
			       KTEST_O_CREAT | KTEST_O_RDWR | KTEST_O_TRUNC, 0644);
	KASSERT_GT(ffd, 0);
	const char *fmsg = "fat16-ok";
	int64_t fw = sys_write((int)ffd, fmsg, strlen(fmsg));
	KASSERT_EQ(fw, (int64_t)strlen(fmsg));
	sys_close((int)ffd);

	char sread[64];
	char fread_buf[64];
	memset(sread, 0, sizeof(sread));
	memset(fread_buf, 0, sizeof(fread_buf));
	sfd = sys_open("/mnt/simple/s1.txt", O_RDONLY, 0);
	KASSERT_GT(sfd, 0);
	KASSERT_EQ(sys_read((int)sfd, sread, sizeof(sread) - 1),
		   (int64_t)strlen(smsg));
	sys_close((int)sfd);
	ffd = sys_open("/mnt/fat/MULTI.TXT", O_RDONLY, 0);
	KASSERT_GT(ffd, 0);
	KASSERT_EQ(sys_read((int)ffd, fread_buf, sizeof(fread_buf) - 1),
		   (int64_t)strlen(fmsg));
	sys_close((int)ffd);
	KASSERT(strcmp(sread, smsg) == 0);
	KASSERT(strcmp(fread_buf, fmsg) == 0);

	char mounts[1024];
	memset(mounts, 0, sizeof(mounts));
	int64_t mfd = sys_open("/proc/mounts", O_RDONLY, 0);
	KASSERT_GT(mfd, 0);
	int64_t rn = sys_read((int)mfd, mounts, sizeof(mounts) - 1);
	sys_close((int)mfd);
	KASSERT_GT(rn, 0);
	KASSERT(contains_text(mounts, "/mnt/simple simplefs"));
	KASSERT(contains_text(mounts, "/mnt/fat fat16"));

	KTEST_END();
}

void ktest_mount_umount_remount_contract(void)
{
	KTEST_BEGIN("mount_umount_remount_contract");

	ktest_ensure_mountpoint_dir("/mnt/um");
	ktest_ensure_mountpoint_dir("/mnt/umfat");

	int64_t m1 = sys_mount("/dev/simple0", "/mnt/um", "simplefs", 0, NULL);
	if (m1 == -EBUSY)
	{
		(void)sys_umount("/mnt/um", 0);
		m1 = sys_mount("/dev/simple0", "/mnt/um", "simplefs", 0, NULL);
	}
	KASSERT_EQ(m1, 0);

	int64_t u = sys_umount("/mnt/um", 0);
	KASSERT_EQ(u, 0);

	int64_t m2 = sys_mount("/dev/simple0", "/mnt/um", "simplefs", 0, NULL);
	KASSERT_EQ(m2, 0);

	const char *fat_src = ktest_fat16_source();
	KASSERT(fat_src != NULL);
	int64_t mf1 = sys_mount(fat_src, "/mnt/umfat", "fat16", 0, NULL);
	if (mf1 == -EBUSY)
	{
		(void)sys_umount("/mnt/umfat", 0);
		mf1 = sys_mount(fat_src, "/mnt/umfat", "fat16", 0, NULL);
	}
	KASSERT_EQ(mf1, 0);

	int64_t uf = sys_umount("/mnt/umfat", 0);
	KASSERT_EQ(uf, 0);

	int64_t mf2 = sys_mount(fat_src, "/mnt/umfat", "fat16", 0, NULL);
	KASSERT_EQ(mf2, 0);

	/* Linux mount(2) remount via MS_REMOUNT|MS_RDONLY (flags arg). */
	int64_t rro = sys_mount(NULL, "/mnt/um", NULL,
				IR0_MS_REMOUNT | IR0_MS_RDONLY, NULL);
	KASSERT_EQ(rro, 0);
	int64_t rrw = sys_mount("ignored", "/mnt/um", "ignored",
				IR0_MS_REMOUNT, NULL);
	KASSERT_EQ(rrw, 0);

	KTEST_END();
}

/*
 * simplefs lives in memory: its source only names the store, like the
 * source of tmpfs, whatever disk name it spells and whether that disk is
 * present or not.
 */
void ktest_simplefs_source_is_a_label(void)
{
	char src[32];
	const char *absent = NULL;

	KTEST_BEGIN("simplefs_source_is_a_label");

	for (uint8_t d = 0; d < MAX_DISKS && !absent; d++)
	{
		const char *name = ir0_block_legacy_name(d);
		dev_t dev = name ? ir0_block_lookup_by_name(name) : 0;

		if (name && !ir0_block_is_present(dev))
			absent = name;
	}
	KASSERT(absent != NULL);
	if (!absent)
	{
		KTEST_END();
		return;
	}
	snprintf(src, sizeof(src), "/dev/%s", absent);

	ktest_ensure_mountpoint_dir("/mnt/slabel");
	KASSERT_EQ(sys_mount(src, "/mnt/slabel", "simplefs", 0, NULL), 0);
	KASSERT_EQ(sys_umount("/mnt/slabel", 0), 0);

	KTEST_END();
}

void ktest_mount_longest_prefix_contract(void)
{
	KTEST_BEGIN("mount_longest_prefix_contract");

	ktest_ensure_mountpoint_dir("/mnt/lp");

	int64_t mt = sys_mount("none", "/mnt/lp", "tmpfs", 0, NULL);
	KASSERT(mt == 0 || mt == -EBUSY);

	ktest_ensure_mountpoint_dir("/mnt/lp/sub");

	int64_t ms = sys_mount("/dev/simplelp", "/mnt/lp/sub", "simplefs", 0, NULL);
	KASSERT(ms == 0 || ms == -EBUSY);

	int64_t ofd = sys_open("/mnt/lp/outer.txt",
			       KTEST_O_CREAT | KTEST_O_RDWR | KTEST_O_TRUNC, 0644);
	KASSERT_GT(ofd, 0);
	const char *omsg = "outer-tmpfs";
	KASSERT_GT(sys_write((int)ofd, omsg, strlen(omsg)), 0);
	sys_close((int)ofd);

	int64_t ifd = sys_open("/mnt/lp/sub/INNER.TXT",
			       KTEST_O_CREAT | KTEST_O_RDWR | KTEST_O_TRUNC, 0644);
	KASSERT_GT(ifd, 0);
	const char *imsg = "inner-simplefs";
	KASSERT_GT(sys_write((int)ifd, imsg, strlen(imsg)), 0);
	sys_close((int)ifd);

	char outer_buf[64];
	char inner_buf[64];
	memset(outer_buf, 0, sizeof(outer_buf));
	memset(inner_buf, 0, sizeof(inner_buf));

	ofd = sys_open("/mnt/lp/outer.txt", O_RDONLY, 0);
	KASSERT_GT(ofd, 0);
	KASSERT_GT(sys_read((int)ofd, outer_buf, sizeof(outer_buf) - 1), 0);
	sys_close((int)ofd);

	ifd = sys_open("/mnt/lp/sub/INNER.TXT", O_RDONLY, 0);
	KASSERT_GT(ifd, 0);
	KASSERT_GT(sys_read((int)ifd, inner_buf, sizeof(inner_buf) - 1), 0);
	sys_close((int)ifd);

	KASSERT(contains_text(outer_buf, "outer-tmpfs"));
	KASSERT(contains_text(inner_buf, "inner-simplefs"));

	/* Same-backend nested mounts must also select the longest prefix. */
	ktest_ensure_mountpoint_dir("/mnt/lp/nested");
	int64_t mn = sys_mount("none", "/mnt/lp/nested", "tmpfs", 0, NULL);
	KASSERT(mn == 0 || mn == -EBUSY);
	int64_t nfd = sys_open("/mnt/lp/nested/private.txt",
			       KTEST_O_CREAT | KTEST_O_RDWR | KTEST_O_TRUNC, 0644);
	KASSERT_GT(nfd, 0);
	KASSERT_GT(sys_write((int)nfd, "nested", 6), 0);
	sys_close((int)nfd);
	KASSERT_EQ(sys_umount("/mnt/lp/nested", 0), 0);
	stat_t nested_st;
	KASSERT(vfs_stat("/mnt/lp/nested/private.txt", &nested_st) < 0);

	KTEST_END();
}

#define KTEST_BLK_SECTORS      4u
#define KTEST_BLK_SECTOR_SIZE  512u
#define KTEST_BLK_MAX_IO       2u
#define KTEST_BLK_NAME         "ktestblk"

static uint8_t ktest_blk_data[KTEST_BLK_SECTORS * KTEST_BLK_SECTOR_SIZE];
static unsigned ktest_blk_read_calls;

static int ktest_blk_read(void *ctx, uint64_t lba, uint32_t count, void *buf)
{
	size_t off;

	(void)ctx;
	if (!buf || count == 0)
		return -EINVAL;
	if (lba + (uint64_t)count > KTEST_BLK_SECTORS)
		return -EINVAL;
	ktest_blk_read_calls++;
	off = (size_t)lba * KTEST_BLK_SECTOR_SIZE;
	memcpy(buf, ktest_blk_data + off, (size_t)count * KTEST_BLK_SECTOR_SIZE);
	return 0;
}

static int ktest_blk_write(void *ctx, uint64_t lba, uint32_t count,
			   const void *buf)
{
	size_t off;

	(void)ctx;
	if (!buf || count == 0)
		return -EINVAL;
	if (lba + (uint64_t)count > KTEST_BLK_SECTORS)
		return -EINVAL;
	off = (size_t)lba * KTEST_BLK_SECTOR_SIZE;
	memcpy(ktest_blk_data + off, buf, (size_t)count * KTEST_BLK_SECTOR_SIZE);
	return 0;
}

static const struct ir0_block_ops ktest_blk_ops = {
	.read = ktest_blk_read,
	.write = ktest_blk_write,
	.flush = NULL,
};

/*
 * The block facade is the only path filesystems use. Exercise it with a
 * registered fake device: the real hda is absent under QEMU, so the hda
 * test alone never reads a sector.
 */
void ktest_block_layer_contract(void)
{
	static struct ir0_block_device dev;
	struct ir0_block_info info;
	dev_t id;
	uint8_t sectors[3 * KTEST_BLK_SECTOR_SIZE] __attribute__((aligned(4)));
	uint8_t pattern[KTEST_BLK_SECTOR_SIZE] __attribute__((aligned(4)));
	int found = -1;
	int i;

	KTEST_BEGIN("block_layer_contract");

	for (i = 0; i < (int)KTEST_BLK_SECTORS; i++)
		memset(ktest_blk_data + i * KTEST_BLK_SECTOR_SIZE, 0x40 + i,
		       KTEST_BLK_SECTOR_SIZE);

	memset(&dev, 0, sizeof(dev));
	dev.ops = &ktest_blk_ops;
	dev.info.sector_size = KTEST_BLK_SECTOR_SIZE;
	dev.info.max_sectors_per_io = KTEST_BLK_MAX_IO;
	dev.info.sector_count = KTEST_BLK_SECTORS;
	dev.info.flags = 0;
	memcpy(dev.info.name, KTEST_BLK_NAME, sizeof(KTEST_BLK_NAME));

	KASSERT_EQ(ir0_block_register(&dev), 0);
	/* Registering the same name twice must not create a second slot. */
	KASSERT_EQ(ir0_block_register(&dev), -EEXIST);

	id = ir0_block_lookup_by_name(KTEST_BLK_NAME);
	KASSERT(id != 0);
	KASSERT(ir0_block_is_present(id));

	KASSERT_EQ(ir0_block_get_info(id, &info), 0);
	KASSERT_EQ(info.sector_size, KTEST_BLK_SECTOR_SIZE);
	KASSERT_EQ(info.max_sectors_per_io, KTEST_BLK_MAX_IO);
	KASSERT_EQ(info.sector_count, (uint64_t)KTEST_BLK_SECTORS);
	KASSERT(strcmp(info.name, KTEST_BLK_NAME) == 0);

	for (i = 0; i < ir0_block_count(); i++)
	{
		const char *name = ir0_block_name_at(i);

		if (name && strcmp(name, KTEST_BLK_NAME) == 0)
		{
			found = i;
			break;
		}
	}
	KASSERT_GE(found, 0);
	if (found >= 0)
		KASSERT_EQ(ir0_block_dev_at(found), id);

	/*
	 * max_sectors_per_io = 2 forces the facade to split this into two
	 * backend reads and to advance the LBA between them.
	 */
	memset(sectors, 0, sizeof(sectors));
	/* add_disk() read the partition table: count from here. */
	ktest_blk_read_calls = 0;
	KASSERT_EQ(ir0_block_read(id, 0, 3, sectors), 0);
	KASSERT_EQ(ktest_blk_read_calls, 2u);
	KASSERT_EQ(memcmp(sectors, ktest_blk_data, sizeof(sectors)), 0);

	/* A write through the facade must be visible to the next read. */
	memset(pattern, 0xEE, sizeof(pattern));
	KASSERT_EQ(ir0_block_write(id, 1, 1, pattern), 0);
	memset(sectors, 0, sizeof(sectors));
	KASSERT_EQ(ir0_block_read(id, 1, 1, sectors), 0);
	KASSERT_EQ(memcmp(sectors, pattern, sizeof(pattern)), 0);

	/* Argument and range validation. */
	KASSERT_EQ(ir0_block_read(id, 0, 0, sectors), -EINVAL);
	KASSERT_EQ(ir0_block_read(id, 0, 1, NULL), -EINVAL);
	KASSERT_EQ(ir0_block_read(id, KTEST_BLK_SECTORS - 1, 2, sectors),
		   -EINVAL);
	KASSERT_EQ(ir0_block_lookup_by_name("ktest-missing"), 0);
	KASSERT_EQ(ir0_block_read(0, 0, 1, sectors), -EINVAL);
	KASSERT_EQ(ir0_block_get_info(0, &info), -EINVAL);

	/* flush is optional: a NULL backend hook is a successful no-op. */
	KASSERT_EQ(ir0_block_flush(id), 0);

	KTEST_END();
}

void ktest_block_hda_read_contract(void)
{
	char buf[512];
	int64_t fd;
	int64_t n;
	dev_t id;
	struct ir0_block_info info;

	KTEST_BEGIN("block_hda_read_contract");

	/*
	 * hda presence depends on the host disk. When absent, assert the
	 * absence contract instead of ending silently; block_layer_contract
	 * covers the read path with a fake device either way.
	 */
	id = ir0_block_lookup_by_name("hda");
	if (!ir0_block_is_present(id))
	{
		KASSERT_EQ(id, 0u);
		KASSERT_EQ(ir0_block_get_info(id, &info), -EINVAL);
		KASSERT_EQ(ir0_block_read(id, 0, 1, buf), -EINVAL);
		KTEST_END();
		return;
	}

	KASSERT_EQ(ir0_block_get_info(id, &info), 0);
	KASSERT_GT(info.sector_count, 0ULL);
	KASSERT_EQ(ir0_block_read(id, 0, 1, buf), 0);

	fd = sys_open("/dev/hda", KTEST_O_RDONLY, 0);
	KASSERT_GT(fd, 0);
	if (fd <= 0)
	{
		KTEST_END();
		return;
	}

	memset(buf, 0, sizeof(buf));
	n = sys_read((int)fd, buf, sizeof(buf));
	sys_close((int)fd);
	KASSERT_EQ(n, (int64_t)sizeof(buf));

	{
		char one_a[512] __attribute__((aligned(4)));
		char one_b[512] __attribute__((aligned(4)));
		char two[1024] __attribute__((aligned(4)));

		memset(one_a, 0, sizeof(one_a));
		memset(one_b, 0, sizeof(one_b));
		memset(two, 0, sizeof(two));
		KASSERT_EQ(ir0_block_read(id, 0, 1, one_a), 0);
		KASSERT_EQ(ir0_block_read(id, 1, 1, one_b), 0);
		KASSERT_EQ(ir0_block_read(id, 0, 2, two), 0);
		KASSERT_EQ(memcmp(two, one_a, 512), 0);
		KASSERT_EQ(memcmp(two + 512, one_b, 512), 0);
	}

	KTEST_END();
}

#define KTEST_DISK_SECTORS       4u
#define KTEST_DISK_SECTOR_SIZE   512u

static uint8_t ktest_disk_data[KTEST_DISK_SECTORS * KTEST_DISK_SECTOR_SIZE];

static int ktest_disk_read(void *ctx, uint64_t lba, uint32_t count, void *buf)
{
	size_t off;

	(void)ctx;
	if (!buf || count == 0 ||
	    lba + (uint64_t)count > KTEST_DISK_SECTORS)
		return -EINVAL;
	off = (size_t)lba * KTEST_DISK_SECTOR_SIZE;
	memcpy(buf, ktest_disk_data + off,
	       (size_t)count * KTEST_DISK_SECTOR_SIZE);
	return 0;
}

static int ktest_disk_write(void *ctx, uint64_t lba, uint32_t count,
			    const void *buf)
{
	size_t off;

	(void)ctx;
	if (!buf || count == 0 ||
	    lba + (uint64_t)count > KTEST_DISK_SECTORS)
		return -EINVAL;
	off = (size_t)lba * KTEST_DISK_SECTOR_SIZE;
	memcpy(ktest_disk_data + off, buf,
	       (size_t)count * KTEST_DISK_SECTOR_SIZE);
	return 0;
}

static const struct ir0_block_ops ktest_disk_ops = {
	.read = ktest_disk_read,
	.write = ktest_disk_write,
	.flush = NULL,
};

static const char *ktest_disk_register(uint8_t *disk_id_out,
				       uint64_t sector_count,
				       uint32_t max_sectors_per_io)
{
	static struct ir0_block_device dev;
	uint8_t d;

	for (d = 1; d < 4; d++)
	{
		const char *candidate = ir0_block_legacy_name(d);
		dev_t id = candidate ? ir0_block_lookup_by_name(candidate) : 0;

		if (!candidate || ir0_block_is_present(id))
			continue;
		memset(&dev, 0, sizeof(dev));
		dev.ops = &ktest_disk_ops;
		dev.info.sector_size = KTEST_DISK_SECTOR_SIZE;
		dev.info.max_sectors_per_io = max_sectors_per_io;
		dev.info.sector_count = sector_count;
		strncpy(dev.info.name, candidate, IR0_BLOCKDEV_NAME_MAX - 1);
		if (ir0_block_register(&dev) == 0)
		{
			*disk_id_out = d;
			return candidate;
		}
	}
	return NULL;
}

/* An open file of the disk or partition @ctx, without a name in /dev. */
static struct file *ktest_bdev_open(devfs_node_t *node, struct bdev_node *ctx)
{
	struct file *f = file_alloc(&bdev_fops, NULL, O_RDWR, NULL);

	if (!f)
		return NULL;
	memset(node, 0, sizeof(*node));
	node->entry.driver_data = ctx;
	f->dev_node = node;
	if (f->op->open(f) != 0)
	{
		f->private_data = NULL;
		fput(f);
		return NULL;
	}
	return f;
}

/*
 * /dev/hd* I/O is byte-addressed. The backend is sector-addressed, so the
 * open file must preserve the intra-sector offset and perform
 * read-modify-write for short writes instead of touching whole sectors.
 */
void ktest_devfs_disk_unaligned_contract(void)
{
	struct bdev_node ctx;
	devfs_node_t node;
	struct file *f;
	uint8_t before[sizeof(ktest_disk_data)];
	uint8_t pattern[600];
	uint8_t out[700];
	const char *name = NULL;
	uint8_t disk_id = 0;
	int64_t n;

	KTEST_BEGIN("devfs_disk_unaligned_contract");

	/* The disk has its data before it is added: add_disk() reads it. */
	for (size_t i = 0; i < sizeof(ktest_disk_data); i++)
		ktest_disk_data[i] = (uint8_t)(i * 7u + 3u);
	name = ktest_disk_register(&disk_id, KTEST_DISK_SECTORS, 2);
	KASSERT(name != NULL);
	KASSERT(disk_id >= 1 && disk_id <= 3);
	if (!name)
	{
		KTEST_END();
		return;
	}

	memset(&ctx, 0, sizeof(ctx));
	ctx.disk_id = disk_id;
	ctx.is_whole = 1;
	f = ktest_bdev_open(&node, &ctx);
	KASSERT(f != NULL);
	if (!f)
	{
		KTEST_END();
		return;
	}

	memset(out, 0, sizeof(out));
	n = f->op->pread(f, out, 4, 0);
	KASSERT_EQ(n, 4);
	KASSERT_EQ(memcmp(out, ktest_disk_data, 4), 0);

	/* Offset 1 starts at byte 1, not at the beginning of sector 0. */
	memset(out, 0, sizeof(out));
	n = f->op->pread(f, out, 512, 1);
	KASSERT_EQ(n, 512);
	KASSERT_EQ(memcmp(out, ktest_disk_data + 1, 511), 0);
	KASSERT_EQ(out[511], ktest_disk_data[512]);

	/* A range crossing a sector boundary keeps the same byte offset. */
	memset(out, 0, sizeof(out));
	n = f->op->pread(f, out, 600, 500);
	KASSERT_EQ(n, 600);
	KASSERT_EQ(memcmp(out, ktest_disk_data + 500, 600), 0);

	/* A short write at offset 3 preserves bytes before and after it. */
	memcpy(before, ktest_disk_data, sizeof(before));
	memset(pattern, 0xA5, sizeof(pattern));
	n = f->op->pwrite(f, pattern, 4, 3);
	KASSERT_EQ(n, 4);
	KASSERT_EQ(f->op->fsync(f), 0);
	KASSERT_EQ(memcmp(ktest_disk_data, before, 3), 0);
	KASSERT_EQ(memcmp(ktest_disk_data + 3, pattern, 4), 0);
	KASSERT_EQ(memcmp(ktest_disk_data + 7, before + 7,
			 sizeof(before) - 7), 0);

	/* A write crossing sectors updates only the requested bytes. */
	memcpy(before, ktest_disk_data, sizeof(before));
	n = f->op->pwrite(f, pattern, 600, 500);
	KASSERT_EQ(n, 600);
	KASSERT_EQ(f->op->fsync(f), 0);
	KASSERT_EQ(memcmp(ktest_disk_data + 500, pattern, 600), 0);
	KASSERT_EQ(memcmp(ktest_disk_data, before, 500), 0);
	KASSERT_EQ(memcmp(ktest_disk_data + 1100, before + 1100,
			 sizeof(before) - 1100), 0);

	/* Reads are clamped to the device extent. */
	memset(out, 0, sizeof(out));
	n = f->op->pread(f, out, 16, KTEST_DISK_SECTORS * 512 - 4);
	KASSERT_EQ(n, 4);
	memset(out, 0, sizeof(out));
	n = f->op->pread(f, out, 16, KTEST_DISK_SECTORS * 512);
	KASSERT_EQ(n, 0);
	n = f->op->pwrite(f, out, 16, KTEST_DISK_SECTORS * 512);
	KASSERT_EQ(n, (int64_t)-ENOSPC);

	/* write(2) goes where the position is, and moves it. */
	memcpy(before, ktest_disk_data, sizeof(before));
	KASSERT_EQ(f->op->llseek(f, 1030, SEEK_SET), (int64_t)1030);
	KASSERT_EQ(f->op->write(f, pattern, 10), (int64_t)10);
	KASSERT_EQ(f->op->fsync(f), 0);
	KASSERT_EQ(f->offset, (uint64_t)1040);
	KASSERT_EQ(memcmp(ktest_disk_data, before, 1030), 0);
	KASSERT_EQ(memcmp(ktest_disk_data + 1030, pattern, 10), 0);
	fput(f);

	KTEST_END();
}

#define KTEST_DISK_HUGE_SECTORS \
	((UINT64_MAX / KTEST_DISK_SECTOR_SIZE) + 1u)

/*
 * A partition is an extent: what is past it belongs to the next one, and
 * one that no longer resolves does not open as the whole disk.
 */
void ktest_devfs_disk_partition_bounds(void)
{
	struct bdev_node ctx;
	devfs_node_t node;
	struct file *f;
	uint8_t sector[KTEST_DISK_SECTOR_SIZE];
	uint8_t pattern[KTEST_DISK_SECTOR_SIZE];
	uint8_t disk_id = 0;
	const char *name;
	uint64_t bytes = 0;
	char part_name[24];
	dev_t part;
	mbr_t *mbr;

	KTEST_BEGIN("devfs_disk_partition_bounds");

	/*
	 * Four real data sectors; the declared size only feeds geometry. The
	 * MBR is there before the disk is added: add_disk() reads it.
	 */
	for (size_t i = 0; i < sizeof(ktest_disk_data); i++)
		ktest_disk_data[i] = (uint8_t)(i * 7u + 3u);
	memset(ktest_disk_data, 0, KTEST_DISK_SECTOR_SIZE);
	mbr = (mbr_t *)ktest_disk_data;
	memcpy(mbr->bootstrap + 440, "\x0d\xf0\xad\xde", 4);
	mbr->partitions[0].system_id = 0x83;
	mbr->partitions[0].start_lba = 1;
	mbr->partitions[0].total_sectors = 2;
	mbr->signature = 0xAA55;
	name = ktest_disk_register(&disk_id, KTEST_DISK_HUGE_SECTORS, 2);
	KASSERT(name != NULL);
	if (!name)
	{
		KTEST_END();
		return;
	}
	KASSERT_EQ(read_partition_table(disk_id), 0);

	memset(&ctx, 0, sizeof(ctx));
	ctx.disk_id = disk_id;
	f = ktest_bdev_open(&node, &ctx);
	KASSERT(f != NULL);
	if (f)
	{
		/* Sector 0 of the partition is sector 1 of the disk. */
		KASSERT_EQ(f->op->pread(f, sector, 512, 0), (int64_t)512);
		KASSERT_EQ(memcmp(sector, ktest_disk_data + 512, 512), 0);
		KASSERT_EQ(f->op->ioctl(f, BLKGETSIZE64, &bytes), (int64_t)0);
		KASSERT_EQ(bytes, (uint64_t)(2 * KTEST_DISK_SECTOR_SIZE));

		/* A write over its end stops there: sector 3 is not its own. */
		memset(pattern, 0x77, sizeof(pattern));
		memcpy(sector, ktest_disk_data + 3 * 512, 512);
		KASSERT_EQ(f->op->pwrite(f, pattern, 512, 768), (int64_t)256);
		KASSERT_EQ(f->op->pwrite(f, pattern, 512, 1024),
			   (int64_t)-ENOSPC);
		KASSERT_EQ(memcmp(ktest_disk_data + 3 * 512, sector, 512), 0);
		KASSERT_EQ(f->op->llseek(f, 1025, SEEK_SET), (int64_t)-EINVAL);
		fput(f);
	}

	/* It is a block device too, for a filesystem or swap. */
	(void)ir0_block_partition_name(part_name, sizeof(part_name), name, 1);
	part = ir0_block_lookup_by_name(part_name);
	KASSERT(part != 0);
	KASSERT_EQ(early_lookup_bdev("PARTUUID=DEADF00D-01"), part);
	KASSERT_EQ(early_lookup_bdev("PARTUUID=deadf00d-02"), 0);
	KASSERT_EQ(ir0_block_sector_count(part), 2u);
	KASSERT_EQ(ir0_block_devt(part), ir0_block_disk_rdev(disk_id, 1));
	KASSERT_EQ(ir0_block_read(part, 1, 1, sector), 0);
	KASSERT_EQ(memcmp(sector, ktest_disk_data + 2 * 512, 512), 0);
	KASSERT_EQ(ir0_block_read(part, 2, 1, sector), -EIO);
	/* The cache holds a sector once, by whatever device it is asked. */
	memset(pattern, 0x99, sizeof(pattern));
	KASSERT_EQ(bdev_write(part, 0, 1, pattern), 0);
	KASSERT_EQ(bdev_read(ir0_block_lookup_by_name(name), 1, 1, sector), 0);
	KASSERT_EQ(memcmp(sector, pattern, 512), 0);
	KASSERT_EQ(bdev_write(part, 2, 1, pattern), -EIO);
	KASSERT_EQ(sync_blockdev(part), 0);
	KASSERT_EQ(memcmp(ktest_disk_data + 512, pattern, 512), 0);

	ctx.partition_number = 7;
	KASSERT(ktest_bdev_open(&node, &ctx) == NULL);

	/* A size in bytes that off_t cannot hold saturates. */
	memset(&ctx, 0, sizeof(ctx));
	ctx.disk_id = disk_id;
	ctx.is_whole = 1;
	f = ktest_bdev_open(&node, &ctx);
	KASSERT(f != NULL);
	if (f)
	{
		KASSERT_EQ(f->op->ioctl(f, BLKGETSIZE64, &bytes), (int64_t)0);
		KASSERT_EQ(bytes, (uint64_t)INT64_MAX & ~511ULL);
		fput(f);
	}

	KTEST_END();
}

/*
 * A protective MBR plus one GPT entry is one partition. An entry size that
 * does not divide the sector is rejected and leaves the disk without any.
 * Reading the table again does not repeat what it has.
 */
void ktest_gpt_partition_table(void)
{
	uint8_t disk_id = 0;
	const char *name;
	gpt_header_t *hdr;
	gpt_partition_entry_t *ent;
	partition_info_t info;

	KTEST_BEGIN("gpt_partition_table");

	name = ktest_disk_register(&disk_id, KTEST_DISK_SECTORS, 1);
	KASSERT(name != NULL);
	if (!name)
	{
		KTEST_END();
		return;
	}

	memset(ktest_disk_data, 0, sizeof(ktest_disk_data));
	ktest_disk_data[450] = 0xEE;
	ktest_disk_data[510] = 0x55;
	ktest_disk_data[511] = 0xAA;

	hdr = (gpt_header_t *)(ktest_disk_data + 512);
	memcpy(hdr->signature, "EFI PART", 8);
	hdr->partition_entry_lba = 2;
	hdr->num_partition_entries = 1;
	hdr->size_of_partition_entry = 128;

	ent = (gpt_partition_entry_t *)(ktest_disk_data + 1024);
	ent->type_guid[0] = 0x11;
	ent->unique_guid[0] = 0x22;
	ent->first_lba = 3;
	ent->last_lba = 3;
	/* The medium changes behind the cache, here and below. */
	KASSERT_EQ(invalidate_bdev(ir0_block_lookup_by_name(name)), 0);

	KASSERT_EQ(read_partition_table(disk_id), 0);
	KASSERT_EQ(read_partition_table(disk_id), 0);
	KASSERT_EQ(get_partition_count(disk_id), 1);
	KASSERT_EQ(get_partition_info(disk_id, 0, &info), 0);
	KASSERT_EQ(info.is_gpt, 1);
	KASSERT_EQ(info.start_lba, 3);
	KASSERT_EQ(info.end_lba, 3);
	KASSERT_EQ(info.total_sectors, 1);
	KASSERT_EQ(info.type_guid[0], 0x11);

	hdr->size_of_partition_entry = 100;
	KASSERT_EQ(invalidate_bdev(ir0_block_lookup_by_name(name)), 0);
	KASSERT_EQ(read_partition_table(disk_id), 0);
	KASSERT_EQ(get_partition_count(disk_id), 0);

	KTEST_END();
}

void ktest_devfs_hci_open_contract(void)
{
	KTEST_BEGIN("devfs_hci_open_contract");

#if CONFIG_ENABLE_BLUETOOTH
	{
		int64_t fd = sys_open("/dev/bluetooth/hci0", O_RDONLY, 0);
		KASSERT_GT(fd, 0);
		if (fd > 0)
			sys_close((int)fd);
	}
#else
	{
		int64_t fd = sys_open("/dev/bluetooth/hci0", O_RDONLY, 0);
		KASSERT(fd < 0);
	}
#endif

	KTEST_END();
}

void ktest_disk_linux_name_contract(void)
{
	char buf[512];
	int64_t fd;
	int64_t n;
	const char *name;
	unsigned int major;
	dev_t dev;

	KTEST_BEGIN("disk_linux_name_contract");

	/* The machine's own disk: other cases leave theirs registered after it. */
	name = ir0_block_name_at(0);
	dev = name ? ir0_block_lookup_by_name(name) : 0;
	KASSERT(name != NULL);
	KASSERT(ir0_block_is_present(dev));
	KASSERT_EQ(ir0_block_disk_id(name), (int)(name && name[0] == 'h' ? name[2] - 'a' : 4));
	/* Linux's fixed majors: IDE 3, SCSI 8; the rest from 254 down, or 259. */
	major = IR0_MAJOR(ir0_block_disk_rdev((uint8_t)ir0_block_disk_id(name), 0));
	if (name && name[0] == 'h')
		KASSERT_EQ((int)major, 3);
	else if (name && name[0] == 's')
		KASSERT_EQ((int)major, 8);
	else
		KASSERT(major >= 240);

	fd = sys_open("/proc/partitions", O_RDONLY, 0);
	KASSERT_GT(fd, 0);
	memset(buf, 0, sizeof(buf));
	n = fd > 0 ? sys_read((int)fd, buf, sizeof(buf) - 1) : -1;
	if (fd > 0)
		sys_close((int)fd);
	KASSERT_GT(n, 0);
	if (name)
		KASSERT(contains_text(buf, name));

	if (name)
	{
		char path[16];

		snprintf(path, sizeof(path), "/dev/%s", name);
		fd = sys_open(path, O_RDONLY, 0);
		KASSERT_GT(fd, 0);
		if (fd > 0)
			sys_close((int)fd);
	}

	KTEST_END();
}

void ktest_hci_socket_contract(void)
{
	int64_t fd;
	struct sockaddr addr;
	uint8_t *raw = (uint8_t *)&addr;

	KTEST_BEGIN("hci_socket_contract");

	fd = sys_socket(AF_BLUETOOTH, SOCK_RAW, 1);
	KASSERT_GT(fd, 0);
	if (fd > 0)
	{
		int64_t br;

		memset(&addr, 0, sizeof(addr));
		raw[0] = AF_BLUETOOTH;
		raw[2] = 0;
		br = sys_bind((int)fd, &addr, 6);
		/* No controller in the test guest: bind fails with ENODEV. */
		KASSERT_EQ(br, (int64_t)-ENODEV);
		sys_close((int)fd);
	}

	KTEST_END();
}

void ktest_usb_node_after_descriptor(void)
{
	int64_t fd;

	KTEST_BEGIN("usb_node_after_descriptor");

	if (!ir0_usb_device_enumerated())
	{
		fd = sys_open("/sys/bus/usb/devices/1-1/idVendor", O_RDONLY, 0);
		KASSERT(fd < 0);
		fd = sys_open("/dev/bus/usb/001/001", O_RDONLY, 0);
		KASSERT(fd < 0);
	}
	else
	{
		char buf[16];
		char topo[16];
		char path[48];

		KASSERT_GT(ir0_usb_topology_name(topo, sizeof(topo)), 0);
		snprintf(path, sizeof(path), "/sys/bus/usb/devices/%s/idVendor", topo);
		fd = sys_open(path, O_RDONLY, 0);
		KASSERT_GT(fd, 0);
		if (fd > 0)
		{
			memset(buf, 0, sizeof(buf));
			KASSERT_GT(sys_read((int)fd, buf, sizeof(buf) - 1), 0);
			sys_close((int)fd);
		}
		fd = sys_open("/dev/bus/usb/001/001", O_RDONLY, 0);
		KASSERT_GT(fd, 0);
		if (fd > 0)
			sys_close((int)fd);
	}

	KTEST_END();
}
