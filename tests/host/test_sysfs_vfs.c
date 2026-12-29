/* SPDX-License-Identifier: GPL-3.0-only */
/**
 * IR0 Kernel — Core system software
 * Copyright (C) 2026  Iván Rodriguez
 *
 * File: test_sysfs_vfs.c
 * Description: Host tests for the sysfs file_system_type: mount, lookup (stat),
 *              readdir, read, write and open.
 */

#include "test_harness_ir0.h"
#include <fs/vfs.h>
#include <ir0/cacheinfo.h>
#include <ir0/device.h>
#include <ir0/errno.h>
#include <ir0/kobject.h>
#include <ir0/libfs.h>
#include <ir0/stat.h>
#include <ir0/statfs.h>
#include <ir0/sysfs.h>
#include <ir0/topology.h>
#include <string.h>

extern struct file_system_type sysfs_fs_type;

/* The inode of a generated file: its path. */
#define AT(name) (&(struct inode){ .i_private = (void *)(name) })

static int read_at(const char *path, char *buf, size_t count, off_t off, size_t *done)
{
	return sysfs_fs_type.io_op->read(AT(path), buf, count, done, off);
}

static int has_entry(const char *dir, const char *name, unsigned char type)
{
	struct vfs_dirent ents[32];
	int n = sysfs_fs_type.i_op->readdir(AT(dir), ents, 32);
	int i;

	for (i = 0; i < n; i++)
	{
		if (strcmp(ents[i].name, name) == 0)
			return ents[i].type == type;
	}
	return 0;
}

void test_sysfs_vfs(void)
{
	static const char *const root_names[] = {
		"block", "bus", "class", "dev", "devices", "firmware", "fs", "kernel", "console",
	};
	static struct class test_class = { .name = "graphics" };
	static struct platform_device parent = { .name = "simple-framebuffer", .id = 0 };
	const struct file_system_type *ops = &sysfs_fs_type;
	struct vfs_dirent ents[16];
	struct ir0_statfs sfs;
	struct device *fb;
	char buf[96];
	stat_t st;
	size_t done;
	int n;
	int i;

	TEST_BEGIN("sysfs_vfs");

	/* What an architecture stores at bring-up, before driver_init(). */
	get_cpu_cacheinfo(0)->num_leaves = 1;
	get_cpu_cacheinfo(0)->info_list[0] = (struct cacheinfo){
		.type = CACHE_TYPE_UNIFIED, .level = 2, .size = 512 * 1024,
		.coherency_line_size = 64, .number_of_sets = 1024,
		.ways_of_associativity = 8, .physical_line_partition = 1,
	};
	store_cpu_topology(0, 0, 3, 1);
	ASSERT_EQ(ksysfs_init(), 0);
	driver_init();
	ASSERT_STR_EQ(sysfs_fs_type.name, "sysfs");
	ASSERT(sysfs_fs_type.fs_flags & FS_NOSUID_DEFAULT);
	/* Linux mounts sysfs on any absolute directory, not only /sys. */
	memset(&sfs, 0, sizeof(sfs));
	ASSERT_EQ(sysfs_fs_type.s_op->statfs(&(struct super_block){ 0 }, &sfs), 0);
	ASSERT_EQ(sfs.f_type, IR0_SYSFS_MAGIC);

	/* Lookup: directories, attributes with their mode and a page of size. */
	ASSERT_EQ(ops->i_op->stat(AT("/sys"), &st), 0);
	ASSERT_EQ(st.st_mode, (mode_t)(S_IFDIR | 0555));
	ASSERT_EQ(ops->i_op->stat(AT("/sys/"), &st), 0);
	ASSERT(S_ISDIR(st.st_mode));
	ASSERT_EQ(ops->i_op->stat(AT("/sys/kernel/"), &st), 0);
	ASSERT(S_ISDIR(st.st_mode));
	ASSERT_EQ(ops->i_op->stat(AT("/sys/firmware/ir0"), &st), 0);
	ASSERT(S_ISDIR(st.st_mode));
	ASSERT_EQ(ops->i_op->stat(AT("/sys/kernel/hostname"), &st), 0);
	ASSERT_EQ(st.st_mode, (mode_t)(S_IFREG | 0644));
	ASSERT_EQ(st.st_size, (off_t)4096);
	ASSERT_EQ(ops->i_op->stat(AT("/sys/kernel/version"), &st), 0);
	ASSERT_EQ(st.st_mode, (mode_t)(S_IFREG | 0444));
	ASSERT_EQ(ops->i_op->stat(AT("/sys/devices/system/cpu/cpu0/online"), &st), 0);
	ASSERT_EQ(st.st_mode, (mode_t)(S_IFREG | 0644));
	ASSERT_EQ(ops->i_op->stat(AT("/sys/devices/system/cpu/cpu1"), &st), -ENOENT);
	ASSERT_EQ(ops->i_op->stat(AT("/sys/nope"), &st), -ENOENT);
	/* The mount point of cgroup2. */
	ASSERT_EQ(ops->i_op->stat(AT("/sys/fs/cgroup"), &st), 0);
	ASSERT_EQ(st.st_mode, (mode_t)(S_IFDIR | 0755));
	ASSERT_EQ(ops->i_op->stat(AT("/sys/kernel/hostname/extra"), &st), -ENOTDIR);
	ASSERT_EQ(ops->i_op->stat(AT("/sysx"), &st), -ENOENT);

	/* Readdir: creation order. */
	n = ops->i_op->readdir(AT("/sys"), ents, 16);
	ASSERT_EQ(n, 9);
	for (i = 0; i < 9; i++)
	{
		ASSERT_STR_EQ(ents[i].name, root_names[i]);
		ASSERT_EQ(ents[i].type, DT_DIR);
	}
	n = ops->i_op->readdir(AT("/sys/kernel"), ents, 16);
	ASSERT_EQ(n, 12);
	ASSERT_STR_EQ(ents[0].name, "hostname");
	ASSERT_EQ(ents[0].type, DT_REG);
	ASSERT_STR_EQ(ents[10].name, "halt");
	ASSERT(has_entry("/sys/kernel", "uevent_seqnum", DT_REG));
	ASSERT(has_entry("/sys/devices/system/cpu", "online", DT_REG));
	ASSERT(has_entry("/sys/devices/system/cpu", "cpu0", DT_DIR));
	ASSERT(has_entry("/sys/bus/cpu/devices", "cpu0", DT_LNK));
	ASSERT_EQ(ops->i_op->readdir(AT("/sys/kernel/version"), ents, 16), -ENOTDIR);
	ASSERT_EQ(ops->i_op->readdir(AT("/sys"), ents, 2), 2);

	/* Read slices the text made for each read. */
	memset(buf, 0, sizeof(buf));
	ASSERT_EQ(read_at("/sys/kernel/version", buf, 4, 0, &done), 0);
	ASSERT_EQ(done, (size_t)4);
	ASSERT_STR_EQ(buf, "ir0-");
	ASSERT_EQ(read_at("/sys/kernel/version", buf, 8, 4, &done), 0);
	ASSERT_EQ(done, (size_t)5);
	ASSERT_EQ(read_at("/sys/kernel/version", buf, 4, 9, &done), 0);
	ASSERT_EQ(done, (size_t)0);
	ASSERT_EQ(read_at("/sys/kernel/version", buf, 4, -1, &done), -EINVAL);
	ASSERT_EQ(read_at("/sys/kernel", buf, 4, 0, &done), -EISDIR);
	ASSERT_EQ(read_at("/sys/missing", buf, 4, 0, &done), -ENOENT);
	memset(buf, 0, sizeof(buf));
	ASSERT_EQ(read_at("/sys/devices/system/cpu/possible", buf, 8, 0, &done), 0);
	ASSERT_STR_EQ(buf, "0\n");

	/* cpuN/topology and cpuN/cache, what is unknown left out. */
	memset(buf, 0, sizeof(buf));
	ASSERT_EQ(read_at("/sys/devices/system/cpu/cpu0/topology/core_id", buf, 8, 0, &done), 0);
	ASSERT_STR_EQ(buf, "3\n");
	memset(buf, 0, sizeof(buf));
	ASSERT_EQ(read_at("/sys/devices/system/cpu/cpu0/topology/physical_package_id", buf, 8, 0,
			  &done), 0);
	ASSERT_STR_EQ(buf, "1\n");
	memset(buf, 0, sizeof(buf));
	ASSERT_EQ(read_at("/sys/devices/system/cpu/cpu0/topology/core_cpus_list", buf, 8, 0, &done),
		  0);
	ASSERT_STR_EQ(buf, "0\n");
	memset(buf, 0, sizeof(buf));
	ASSERT_EQ(read_at("/sys/devices/system/cpu/cpu0/cache/index0/size", buf, 8, 0, &done), 0);
	ASSERT_STR_EQ(buf, "512K\n");
	memset(buf, 0, sizeof(buf));
	ASSERT_EQ(read_at("/sys/devices/system/cpu/cpu0/cache/index0/type", buf, 16, 0, &done), 0);
	ASSERT_STR_EQ(buf, "Unified\n");
	memset(buf, 0, sizeof(buf));
	ASSERT_EQ(read_at("/sys/devices/system/cpu/cpu0/cache/index0/shared_cpu_map", buf, 8, 0,
			  &done), 0);
	ASSERT_STR_EQ(buf, "1\n");
	ASSERT_EQ(ops->i_op->stat(AT("/sys/devices/system/cpu/cpu0/cache/index0/id"), &st), -ENOENT);
	ASSERT_EQ(ops->i_op->stat(AT("/sys/devices/system/cpu/cpu0/cache/index1"), &st), -ENOENT);

	/* Write: a whole value from offset 0. */
	ASSERT_EQ(ops->io_op->write(AT("/sys/kernel/version"), "x", 1, &done, 0), -EACCES);
	ASSERT_EQ(ops->io_op->write(AT("/sys/kernel/hostname"), "box\n", 4, &done, 0), 0);
	ASSERT_EQ(done, (size_t)4);
	ASSERT_EQ(ops->io_op->write(AT("/sys/kernel/hostname"), "box\n", 4, &done, 9), -EINVAL);
	memset(buf, 0, sizeof(buf));
	ASSERT_EQ(read_at("/sys/kernel/hostname", buf, sizeof(buf), 0, &done), 0);
	ASSERT_STR_EQ(buf, "box\n");
	ASSERT_EQ(ops->io_op->write(AT("/sys/devices/system/cpu/cpu0/online"), "0\n", 2, &done, 0),
		  -EOPNOTSUPP);
	ASSERT_EQ(ops->io_op->write(AT("/sys/kernel"), "x", 1, &done, 0), -EISDIR);

	/* A class device: relative links, followed on the way. */
	ASSERT_EQ(platform_device_register(&parent), 0);
	fb = device_create(&test_class, &parent.dev, IR0_MKDEV(29, 0), NULL, "fb0");
	ASSERT(fb != NULL);
	ASSERT_EQ(ops->i_op->stat(AT("/sys/class/graphics/fb0"), &st), 0);
	ASSERT(S_ISLNK(st.st_mode));
	memset(buf, 0, sizeof(buf));
	ASSERT_EQ(ops->i_op->readlink(AT("/sys/class/graphics/fb0"), buf, sizeof(buf)),
		  (int)strlen("../../devices/platform/simple-framebuffer.0/graphics/fb0"));
	ASSERT_STR_EQ(buf, "../../devices/platform/simple-framebuffer.0/graphics/fb0");
	memset(buf, 0, sizeof(buf));
	ASSERT(ops->i_op->readlink(AT("/sys/dev/char/29:0"), buf, sizeof(buf)) > 0);
	ASSERT_STR_EQ(buf, "../../devices/platform/simple-framebuffer.0/graphics/fb0");
	memset(buf, 0, sizeof(buf));
	ASSERT(ops->i_op->readlink(AT("/sys/class/graphics/fb0/device"), buf, sizeof(buf)) > 0);
	ASSERT_STR_EQ(buf, "../../../simple-framebuffer.0");
	memset(buf, 0, sizeof(buf));
	ASSERT(ops->i_op->readlink(AT("/sys/class/graphics/fb0/device/subsystem"), buf, sizeof(buf)) > 0);
	ASSERT_STR_EQ(buf, "../../../bus/platform");
	memset(buf, 0, sizeof(buf));
	ASSERT_EQ(read_at("/sys/dev/char/29:0/dev", buf, sizeof(buf), 0, &done), 0);
	ASSERT_STR_EQ(buf, "29:0\n");
	memset(buf, 0, sizeof(buf));
	ASSERT_EQ(read_at("/sys/class/graphics/fb0/uevent", buf, sizeof(buf), 0, &done), 0);
	ASSERT_STR_EQ(buf, "MAJOR=29\nMINOR=0\nDEVNAME=fb0\n");
	ASSERT(has_entry("/sys/bus/platform/devices", "simple-framebuffer.0", DT_LNK));
	ASSERT_EQ(ops->i_op->readlink(AT("/sys/kernel/version"), buf, sizeof(buf)), -EINVAL);

	/* Removing the device removes every link to it. */
	device_destroy(&test_class, IR0_MKDEV(29, 0));
	ASSERT_EQ(ops->i_op->stat(AT("/sys/class/graphics/fb0"), &st), -ENOENT);
	ASSERT_EQ(ops->i_op->stat(AT("/sys/dev/char/29:0"), &st), -ENOENT);
	ASSERT_EQ(ops->i_op->stat(AT("/sys/devices/platform/simple-framebuffer.0"), &st), 0);

	ASSERT_EQ(ops->io_op->truncate(AT("/sys/kernel/hostname"), 0), 0);
	ASSERT_EQ(ops->io_op->truncate(AT("/sys/kernel"), 0), -EISDIR);
	ASSERT(ops->i_op->create == NULL);

	TEST_END();
}
