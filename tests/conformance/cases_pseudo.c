/**
 * IR0 Kernel — Core system software
 * Copyright (C) 2026  Iván Rodriguez
 *
 * This file is part of the IR0 Operating System.
 * Distributed under the terms of the GNU General Public License v3.0.
 * See the LICENSE file in the project root for full license information.
 *
 * File: cases_pseudo.c
 * Description: /dev, /dev/shm, /proc and /sys are filesystems the path
 *              walk enters like any other: names, special files, symlinks
 *              and ".." behave as on Linux.
 */

/* SPDX-License-Identifier: GPL-3.0-only */

#include "conf.h"

#include <dirent.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/statfs.h>
#include <sys/un.h>

#define TMPFS_MAGIC 0x01021994L

static const char hello[] = "hello world";

struct conf_dirent64
{
	unsigned long d_ino;
	long d_off;
	unsigned short d_reclen;
	unsigned char d_type;
	char d_name[];
};

/*
 * The Linux runner boots with an empty /dev and no /proc: mount what the
 * case needs when the guest init did not (IR0 mounts all of it at boot).
 */
static void conf_mounts(void)
{
	struct stat st;
	struct statfs sf;

	if (S4(SYS_newfstatat, AT_FDCWD, "/proc/self", &st, 0) != 0)
	{
		(void)S3(SYS_mkdirat, AT_FDCWD, "/proc", 0555);
		(void)S5(SYS_mount, "proc", "/proc", "proc", 0, 0);
	}
	if (S4(SYS_newfstatat, AT_FDCWD, "/sys/kernel", &st, 0) != 0)
	{
		(void)S3(SYS_mkdirat, AT_FDCWD, "/sys", 0555);
		(void)S5(SYS_mount, "sysfs", "/sys", "sysfs", 0, 0);
	}
	if (S4(SYS_newfstatat, AT_FDCWD, "/dev/null", &st, 0) != 0)
	{
		(void)S3(SYS_mkdirat, AT_FDCWD, "/dev", 0755);
		(void)S5(SYS_mount, "devtmpfs", "/dev", "devtmpfs", 0, 0);
	}
	if (S2(SYS_statfs, "/dev/shm", &sf) != 0 || sf.f_type != TMPFS_MAGIC)
	{
		(void)S3(SYS_mkdirat, AT_FDCWD, "/dev/shm", 01777);
		(void)S5(SYS_mount, "tmpfs", "/dev/shm", "tmpfs", 0, 0);
	}
}

/* The d_type of @name in directory @path, or -errno; -ENOENT if absent. */
static long dir_type(const char *path, const char *name)
{
	char buf[2048];
	long fd = S4(SYS_openat, AT_FDCWD, path, O_RDONLY | O_DIRECTORY, 0);
	long found = -ENOENT;
	long n;

	if (fd < 0)
		return fd;
	while (found < 0 && (n = S3(SYS_getdents64, fd, buf, sizeof(buf))) > 0)
	{
		long off = 0;

		while (off < n)
		{
			struct conf_dirent64 *d = (struct conf_dirent64 *)(buf + off);

			if (rt_streq(d->d_name, name))
				found = d->d_type;
			off += d->d_reclen;
		}
	}
	(void)S1(SYS_close, fd);
	return found;
}

static int same_file(const char *a, const char *b)
{
	struct stat sa;
	struct stat sb;

	if (S4(SYS_newfstatat, AT_FDCWD, a, &sa, 0) != 0 ||
	    S4(SYS_newfstatat, AT_FDCWD, b, &sb, 0) != 0)
		return 0;
	return sa.st_dev == sb.st_dev && sa.st_ino == sb.st_ino;
}

/* The /proc/self/fd/N of a named file: an open fd's path. */
static void fd_link(char *out, size_t cap, long fd, const char *rest)
{
	out[0] = '\0';
	rt_cat(out, cap, "/proc/self/fd/");
	rt_catn(out, cap, fd);
	rt_cat(out, cap, rest);
}

/* /proc/self and /proc/self/fd/N are symlinks the walk follows anywhere. */
int fs_proc_self_walk(void)
{
	char path[64];
	char buf[8];
	long fd;
	long d;
	long fd2;

	conf_mounts();
	EXPECT(S3(SYS_mkdirat, AT_FDCWD, "d", 0755), 0);
	OK(fd, conf_creat("d/f", hello));
	OK(d, S4(SYS_openat, AT_FDCWD, "d", O_RDONLY | O_DIRECTORY, 0));
	fd_link(path, sizeof(path), fd, "");
	CHECK(same_file(path, "d/f"));
	OK(fd2, S4(SYS_openat, AT_FDCWD, path, O_RDONLY, 0));
	EXPECT(S3(SYS_read, fd2, buf, 5), 5);
	CHECK(rt_memeq(buf, "hello", 5));
	EXPECT(S1(SYS_close, fd2), 0);
	fd_link(path, sizeof(path), d, "/f");
	CHECK(same_file(path, "d/f"));
	fd_link(path, sizeof(path), d, "");
	EXPECT(dir_type(path, "f"), DT_REG);
	EXPECT(dir_type("/proc/self/fd", "0") >= 0, 1);
	EXPECT(S1(SYS_close, d), 0);
	EXPECT(S1(SYS_close, fd), 0);
	return CONF_PASS;
}
