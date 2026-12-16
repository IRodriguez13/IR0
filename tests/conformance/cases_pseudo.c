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
#include <time.h>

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
	/* udev's links; IR0 makes them with devtmpfs. */
	(void)S3(SYS_symlinkat, "/proc/self/fd/0", AT_FDCWD, "/dev/stdin");
	(void)S3(SYS_symlinkat, "/proc/self/fd", AT_FDCWD, "/dev/fd");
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

/* stat and getdents of /dev, /proc/self and /sys through the walk. */
int fs_pseudo_namei(void)
{
	struct stat st;

	conf_mounts();
	EXPECT(S4(SYS_newfstatat, AT_FDCWD, "/dev", &st, 0), 0);
	CHECK(S_ISDIR(st.st_mode));
	CHECK(same_file("/dev/./null", "/dev/null"));
	CHECK(same_file("/dev/../dev/null", "/dev/null"));
	EXPECT(S4(SYS_newfstatat, AT_FDCWD, "/dev/null", &st, 0), 0);
	CHECK(S_ISCHR(st.st_mode));
	EXPECT(st.st_rdev, 0x103);
	EXPECT(dir_type("/dev", "null"), DT_CHR);
	EXPECT_ERR(S4(SYS_newfstatat, AT_FDCWD, "/dev/null/x", &st, 0), ENOTDIR);
	EXPECT(dir_type("/proc/self", "status"), DT_REG);
	EXPECT(dir_type("/proc", "self"), DT_LNK);
	CHECK(same_file("/proc/self/.", "/proc/self"));
	EXPECT(dir_type("/sys", "kernel"), DT_DIR);
	CHECK(same_file("/sys/kernel/../kernel", "/sys/kernel"));
	return CONF_PASS;
}

/* A syslogd binds /dev/log and its clients connect to it (Linux devtmpfs). */
int fs_dev_log_socket(void)
{
	struct sockaddr_un addr;
	struct stat st;
	unsigned int len;
	char buf[8];
	long s;
	long c;

	conf_mounts();
	rt_fill(&addr, 0, sizeof(addr));
	addr.sun_family = AF_UNIX;
	rt_copy(addr.sun_path, "/dev/log", 9);
	len = (unsigned int)(sizeof(addr.sun_family) + 9);
	(void)S3(SYS_unlinkat, AT_FDCWD, "/dev/log", 0);
	OK(s, S3(SYS_socket, AF_UNIX, SOCK_DGRAM, 0));
	EXPECT(S3(SYS_bind, s, &addr, len), 0);
	EXPECT(S4(SYS_newfstatat, AT_FDCWD, "/dev/log", &st, 0), 0);
	CHECK(S_ISSOCK(st.st_mode));
	EXPECT(dir_type("/dev", "log"), DT_SOCK);
	OK(c, S3(SYS_socket, AF_UNIX, SOCK_DGRAM, 0));
	EXPECT(S3(SYS_connect, c, &addr, len), 0);
	EXPECT(S3(SYS_write, c, "<13>hi", 6), 6);
	EXPECT(S3(SYS_read, s, buf, sizeof(buf)), 6);
	CHECK(rt_memeq(buf, "<13>hi", 6));
	EXPECT(S1(SYS_close, c), 0);
	EXPECT(S1(SYS_close, s), 0);
	EXPECT(S3(SYS_unlinkat, AT_FDCWD, "/dev/log", 0), 0);
	return CONF_PASS;
}

/* /dev keeps FIFOs and symlinks like any tmpfs. */
int fs_dev_fifo_symlink(void)
{
	char buf[8];
	int status = 0;
	struct stat st;
	long pid;
	long fd;

	conf_mounts();
	(void)S3(SYS_unlinkat, AT_FDCWD, "/dev/conf_p", 0);
	(void)S3(SYS_unlinkat, AT_FDCWD, "/dev/conf_l", 0);
	EXPECT(S4(SYS_mknodat, AT_FDCWD, "/dev/conf_p", S_IFIFO | 0600, 0), 0);
	EXPECT(S3(SYS_symlinkat, "null", AT_FDCWD, "/dev/conf_l"), 0);
	EXPECT(S4(SYS_newfstatat, AT_FDCWD, "/dev/conf_l", &st, AT_SYMLINK_NOFOLLOW), 0);
	CHECK(S_ISLNK(st.st_mode));
	EXPECT(dir_type("/dev", "conf_p"), DT_FIFO);
	OK(fd, S4(SYS_openat, AT_FDCWD, "/dev/conf_l", O_WRONLY, 0));
	EXPECT(S3(SYS_write, fd, "x", 1), 1);
	EXPECT(S1(SYS_close, fd), 0);
	pid = rt_fork();
	if (pid == 0)
	{
		long w = S4(SYS_openat, AT_FDCWD, "/dev/conf_p", O_WRONLY, 0);

		rt_exit(w >= 0 && S3(SYS_write, w, "fifo", 4) == 4 ? 0 : 1);
	}
	CHECK(pid > 0);
	OK(fd, S4(SYS_openat, AT_FDCWD, "/dev/conf_p", O_RDONLY, 0));
	EXPECT(S3(SYS_read, fd, buf, sizeof(buf)), 4);
	CHECK(rt_memeq(buf, "fifo", 4));
	EXPECT(rt_wait(pid, &status, 0), pid);
	EXPECT((status >> 8) & 0xff, 0);
	EXPECT(S1(SYS_close, fd), 0);
	EXPECT(S3(SYS_unlinkat, AT_FDCWD, "/dev/conf_p", 0), 0);
	EXPECT(S3(SYS_unlinkat, AT_FDCWD, "/dev/conf_l", 0), 0);
	return CONF_PASS;
}

/* A node made with mknod in /dev opens the driver its numbers name. */
int fs_dev_mknod_driver(void)
{
	unsigned char buf[4] = { 1, 1, 1, 1 };
	struct stat st;
	long fd;

	conf_mounts();
	(void)S3(SYS_unlinkat, AT_FDCWD, "/dev/conf_zero", 0);
	/* (1, 5) is /dev/zero. */
	EXPECT(S4(SYS_mknodat, AT_FDCWD, "/dev/conf_zero", S_IFCHR | 0600, 0x105), 0);
	EXPECT(S4(SYS_newfstatat, AT_FDCWD, "/dev/conf_zero", &st, 0), 0);
	CHECK(S_ISCHR(st.st_mode));
	EXPECT(st.st_rdev, 0x105);
	OK(fd, S4(SYS_openat, AT_FDCWD, "/dev/conf_zero", O_RDONLY, 0));
	EXPECT(S3(SYS_read, fd, buf, sizeof(buf)), 4);
	CHECK(buf[0] == 0 && buf[3] == 0);
	EXPECT(S1(SYS_close, fd), 0);
	EXPECT(S3(SYS_unlinkat, AT_FDCWD, "/dev/conf_zero", 0), 0);
	return CONF_PASS;
}

/* shm_open(3) is open(2) on the tmpfs at /dev/shm: a shared mapping. */
int fs_shm_tmpfs(void)
{
	struct statfs sf;
	struct stat st;
	char *a;
	char *b;
	long fd;
	long fd2;

	conf_mounts();
	EXPECT(S2(SYS_statfs, "/dev/shm", &sf), 0);
	EXPECT(sf.f_type, TMPFS_MAGIC);
	(void)S3(SYS_unlinkat, AT_FDCWD, "/dev/shm/conf", 0);
	OK(fd, S4(SYS_openat, AT_FDCWD, "/dev/shm/conf",
		  O_RDWR | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, 0600));
	EXPECT(S2(SYS_ftruncate, fd, 4096), 0);
	EXPECT(S2(SYS_fstatfs, fd, &sf), 0);
	EXPECT(sf.f_type, TMPFS_MAGIC);
	EXPECT(S4(SYS_newfstatat, AT_FDCWD, "/dev/shm/conf", &st, 0), 0);
	CHECK(S_ISREG(st.st_mode));
	EXPECT(st.st_size, 4096);
	OK(fd2, S4(SYS_openat, AT_FDCWD, "/dev/shm/conf", O_RDWR | O_NOFOLLOW, 0));
	a = (char *)S6(SYS_mmap, 0, 4096, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
	b = (char *)S6(SYS_mmap, 0, 4096, PROT_READ | PROT_WRITE, MAP_SHARED, fd2, 0);
	CHECK((long)a > 0 && (long)b > 0);
	a[100] = 'z';
	CHECK(b[100] == 'z');
	EXPECT(S2(SYS_munmap, (long)a, 4096), 0);
	EXPECT(S2(SYS_munmap, (long)b, 4096), 0);
	EXPECT(S1(SYS_close, fd2), 0);
	EXPECT(S1(SYS_close, fd), 0);
	/* shm_unlink(3) is unlink(2). */
	EXPECT(S3(SYS_unlinkat, AT_FDCWD, "/dev/shm/conf", 0), 0);
	EXPECT_ERR(S4(SYS_openat, AT_FDCWD, "/dev/shm/conf", O_RDWR, 0), ENOENT);
	(void)hello;
	return CONF_PASS;
}

/* ".." is the parent of the directory the walk reached, symlinks included. */
int fs_proc_dotdot(void)
{
	char path[64];
	long d;

	conf_mounts();
	EXPECT(S3(SYS_mkdirat, AT_FDCWD, "d", 0755), 0);
	EXPECT(S3(SYS_mkdirat, AT_FDCWD, "d/e", 0755), 0);
	EXPECT(S3(SYS_symlinkat, "d/e", AT_FDCWD, "l"), 0);
	CHECK(same_file("l/..", "d"));
	OK(d, S4(SYS_openat, AT_FDCWD, "d/e", O_RDONLY | O_DIRECTORY, 0));
	fd_link(path, sizeof(path), d, "/..");
	CHECK(same_file(path, "d"));
	fd_link(path, sizeof(path), d, "/../..");
	CHECK(same_file(path, "."));
	EXPECT(S1(SYS_close, d), 0);
	CHECK(same_file("/proc/self/..", "/proc"));
	CHECK(same_file("/proc/self/fd/..", "/proc/self"));
	return CONF_PASS;
}

/*
 * /proc/self/fd/N of a pipe is the pipe (Linux proc_fd_link()): opening it,
 * directly or through /dev/stdin and /dev/fd, gives a new end of it.
 */
int fs_proc_fd_pipe_reopen(void)
{
	char path[64];
	char buf[8];
	int status = 0;
	long p[2];
	int pi[2];
	long pid;
	long fd;

	conf_mounts();
	EXPECT(S2(SYS_pipe2, pi, 0), 0);
	p[0] = pi[0];
	p[1] = pi[1];
	/* Like `echo abc | cat /dev/stdin`. */
	pid = rt_fork();
	if (pid == 0)
	{
		long in;
		long n;

		if (S3(SYS_dup3, p[0], 0, 0) != 0)
			rt_exit(2);
		(void)S1(SYS_close, p[1]);
		in = S4(SYS_openat, AT_FDCWD, "/dev/stdin", O_RDONLY, 0);
		if (in < 0)
			rt_exit(3);
		n = S3(SYS_read, in, buf, 3);
		rt_exit(n == 3 && rt_memeq(buf, "abc", 3) ? 0 : 4);
	}
	CHECK(pid > 0);
	EXPECT(S3(SYS_write, p[1], "abc", 3), 3);
	EXPECT(rt_wait(pid, &status, 0), pid);
	EXPECT((status >> 8) & 0xff, 0);
	/* A new write end of the same pipe. */
	fd_link(path, sizeof(path), p[1], "");
	OK(fd, S4(SYS_openat, AT_FDCWD, path, O_WRONLY, 0));
	EXPECT(S3(SYS_write, fd, "xy", 2), 2);
	EXPECT(S1(SYS_close, fd), 0);
	EXPECT(S3(SYS_read, p[0], buf, sizeof(buf)), 2);
	CHECK(rt_memeq(buf, "xy", 2));
	/* And a read end, through /dev/fd. */
	path[0] = '\0';
	rt_cat(path, sizeof(path), "/dev/fd/");
	rt_catn(path, sizeof(path), p[0]);
	OK(fd, S4(SYS_openat, AT_FDCWD, path, O_RDONLY, 0));
	EXPECT(S3(SYS_write, p[1], "z", 1), 1);
	EXPECT(S3(SYS_read, fd, buf, 1), 1);
	CHECK(buf[0] == 'z');
	EXPECT(S1(SYS_close, fd), 0);
	EXPECT(S1(SYS_close, p[0]), 0);
	EXPECT(S1(SYS_close, p[1]), 0);
	return CONF_PASS;
}

/* A socket cannot be opened, through its /proc/self/fd link either. */
int fs_proc_fd_socket_enxio(void)
{
	char path[64];
	int sv[2];

	conf_mounts();
	EXPECT(S4(SYS_socketpair, AF_UNIX, SOCK_STREAM, 0, sv), 0);
	fd_link(path, sizeof(path), sv[0], "");
	EXPECT_ERR(S4(SYS_openat, AT_FDCWD, path, O_RDWR, 0), ENXIO);
	EXPECT(S1(SYS_close, sv[0]), 0);
	EXPECT(S1(SYS_close, sv[1]), 0);
	return CONF_PASS;
}

/* 2020-01-01: later than any clock that was never set, earlier than any run. */
#define SANE_DATE 1577836800L

static int dated(const char *path)
{
	struct timespec now;
	struct stat st;

	if (S4(SYS_newfstatat, AT_FDCWD, path, &st, AT_SYMLINK_NOFOLLOW) != 0)
		return -1;
	if (S2(SYS_clock_gettime, CLOCK_REALTIME, &now) != 0)
		return -2;
	if (st.st_mtim.tv_sec < SANE_DATE || st.st_atim.tv_sec < SANE_DATE ||
	    st.st_ctim.tv_sec < SANE_DATE)
		return -3;
	return st.st_mtim.tv_sec <= now.tv_sec + 1 ? 0 : -4;
}

/* ls -l of /dev, /proc and /sys shows when the node appeared, not 1970. */
int fs_pseudo_files_have_dates(void)
{
	conf_mounts();
	EXPECT(dated("/proc"), 0);
	EXPECT(dated("/proc/version"), 0);
	EXPECT(dated("/proc/self/status"), 0);
	EXPECT(dated("/sys/kernel"), 0);
	EXPECT(dated("/dev"), 0);
	EXPECT(dated("/dev/null"), 0);
	EXPECT(dated("/dev/tty"), 0);
	EXPECT(dated("/dev/fd"), 0);
	return CONF_PASS;
}

/*
 * The type and number of @path are @type and (@major, @minor) when it exists:
 * a machine need not have the device.
 */
static int dev_is(const char *path, unsigned int type, unsigned long major,
		  unsigned long minor)
{
	struct stat st;

	if (S4(SYS_newfstatat, AT_FDCWD, path, &st, 0) != 0)
		return 0;
	if ((st.st_mode & S_IFMT) != type)
		return -1;
	return (unsigned long)st.st_rdev == (major << 8 | minor) ? 0 : -2;
}

/* Linux admin-guide/devices.txt numbers; a disk is a block device. */
int fs_dev_canonical_numbers(void)
{
	conf_mounts();
	(void)S5(SYS_mount, "devtmpfs", "/dev", "devtmpfs", 0, 0);
	EXPECT(dev_is("/dev/null", S_IFCHR, 1, 3), 0);
	EXPECT(dev_is("/dev/kmsg", S_IFCHR, 1, 11), 0);
	EXPECT(dev_is("/dev/hda", S_IFBLK, 3, 0), 0);
	EXPECT(dev_is("/dev/hda1", S_IFBLK, 3, 1), 0);
	EXPECT(dev_is("/dev/hdb", S_IFBLK, 3, 64), 0);
	EXPECT(dev_is("/dev/hdc", S_IFBLK, 22, 0), 0);
	EXPECT(dev_is("/dev/hdd", S_IFBLK, 22, 64), 0);
	EXPECT(dev_is("/dev/tty0", S_IFCHR, 4, 0), 0);
	EXPECT(dev_is("/dev/tty1", S_IFCHR, 4, 1), 0);
	EXPECT(dev_is("/dev/ptmx", S_IFCHR, 5, 2), 0);
	EXPECT(dev_is("/dev/fb0", S_IFCHR, 29, 0), 0);
	return CONF_PASS;
}

static unsigned char dev_buf[65536];

/* mem(4), null(4) and full(4): whole requests, and no use of the buffer. */
int fs_dev_memory_devices(void)
{
	struct stat st;
	unsigned long i;
	long fd;

	conf_mounts();
	(void)S5(SYS_mount, "devtmpfs", "/dev", "devtmpfs", 0, 0);
	OK(fd, S3(SYS_openat, AT_FDCWD, "/dev/zero", O_RDWR));
	for (i = 0; i < sizeof(dev_buf); i++)
		dev_buf[i] = 0x5a;
	EXPECT(S3(SYS_read, fd, dev_buf, sizeof(dev_buf)), sizeof(dev_buf));
	for (i = 0; i < sizeof(dev_buf) && dev_buf[i] == 0; i++)
		;
	EXPECT(i, sizeof(dev_buf));
	EXPECT_ERR(S3(SYS_read, fd, 8, 16), EFAULT);
	EXPECT(S3(SYS_write, fd, dev_buf, sizeof(dev_buf)), sizeof(dev_buf));
	EXPECT(S3(SYS_lseek, fd, 4096, SEEK_SET), 0);
	EXPECT(S1(SYS_close, fd), 0);

	OK(fd, S3(SYS_openat, AT_FDCWD, "/dev/null", O_RDWR));
	EXPECT(S3(SYS_read, fd, dev_buf, 16), 0);
	EXPECT(S3(SYS_write, fd, dev_buf, sizeof(dev_buf)), sizeof(dev_buf));
	EXPECT(S3(SYS_lseek, fd, 4096, SEEK_SET), 0);
	EXPECT_ERR(S3(SYS_ioctl, fd, 0x1234, 0), ENOTTY);
	EXPECT(S1(SYS_close, fd), 0);

	OK(fd, S3(SYS_openat, AT_FDCWD, "/dev/full", O_RDWR));
	EXPECT_ERR(S3(SYS_write, fd, dev_buf, 1), ENOSPC);
	EXPECT(S3(SYS_read, fd, dev_buf, sizeof(dev_buf)), sizeof(dev_buf));
	EXPECT(S1(SYS_close, fd), 0);

	EXPECT(S4(SYS_newfstatat, AT_FDCWD, "/dev/urandom", &st, 0), 0);
	EXPECT(st.st_mode & 0777, 0666);
	return CONF_PASS;
}

/* random(4): whole requests, no short cycle, entropy ioctls. */
int fs_dev_random(void)
{
	static const char *const names[] = { "/dev/urandom", "/dev/random" };
	unsigned long same;
	unsigned long i;
	int bits = 0;
	int n;

	conf_mounts();
	(void)S5(SYS_mount, "devtmpfs", "/dev", "devtmpfs", 0, 0);
	for (n = 0; n < 2; n++)
	{
		long fd;

		OK(fd, S3(SYS_openat, AT_FDCWD, names[n], O_RDWR));
		EXPECT(S3(SYS_read, fd, dev_buf, sizeof(dev_buf)),
		       sizeof(dev_buf));
		/*
		 * The low byte of a power-of-two congruential generator
		 * comes back every 256 bytes; of random data, 1 in 256 does.
		 */
		same = 0;
		for (i = 0; i + 256 < sizeof(dev_buf); i++)
			same += dev_buf[i] == dev_buf[i + 256];
		CHECK(same > 128 && same < 512);
		EXPECT(S3(SYS_write, fd, dev_buf, 100), 100);
		EXPECT_ERR(S3(SYS_read, fd, 8, 16), EFAULT);
		EXPECT(S3(SYS_ioctl, fd, 0x80045200UL, &bits), 0);
		EXPECT(bits, 256);
		EXPECT_ERR(S3(SYS_ioctl, fd, 0x80045200UL, 8), EFAULT);
		EXPECT(S1(SYS_close, fd), 0);
	}
	return CONF_PASS;
}

/* /dev/ipc took user pointers without a check, on a node of mode 0666. */
int fs_dev_only_linux_devices(void)
{
	conf_mounts();
	(void)S5(SYS_mount, "devtmpfs", "/dev", "devtmpfs", 0, 0);
	EXPECT_ERR(S3(SYS_openat, AT_FDCWD, "/dev/ipc", O_RDWR), ENOENT);
	return CONF_PASS;
}

/* getrandom(2): flags, faults, and no value twice. */
int proc_getrandom(void)
{
	unsigned long word[64];
	unsigned long i;
	unsigned long j;

	EXPECT_ERR(S3(SYS_getrandom, word, 8, 0x8), EINVAL);
	EXPECT_ERR(S3(SYS_getrandom, word, 8, 0x2 | 0x4), EINVAL);
	EXPECT_ERR(S3(SYS_getrandom, 8, 8, 0), EFAULT);
	EXPECT(S3(SYS_getrandom, word, 0, 0), 0);
	EXPECT(S3(SYS_getrandom, dev_buf, sizeof(dev_buf), 0x1),
	       sizeof(dev_buf));
	for (i = 0; i < 64; i++)
	{
		EXPECT(S3(SYS_getrandom, &word[i], sizeof(word[i]), i % 3), 8);
		for (j = 0; j < i; j++)
			CHECK(word[i] != word[j]);
	}
	return CONF_PASS;
}

/* tmpfs keeps the three times of inode(7). */
int fs_tmpfs_times(void)
{
	const struct timespec set[2] = { { .tv_sec = SANE_DATE },
					 { .tv_sec = SANE_DATE + 100 } };
	const struct timespec now_omit[2] = { { .tv_nsec = UTIME_NOW },
					      { .tv_nsec = UTIME_OMIT } };
	struct stat st;
	long fd;

	conf_mounts();
	EXPECT(S3(SYS_mkdirat, AT_FDCWD, "tt", 0755), 0);
	EXPECT(S5(SYS_mount, "none", "tt", "tmpfs", 0, 0), 0);
	OK(fd, S4(SYS_openat, AT_FDCWD, "tt/f", O_CREAT | O_RDWR, 0644));
	EXPECT(S4(SYS_utimensat, AT_FDCWD, "tt/f", set, 0), 0);
	EXPECT(S4(SYS_newfstatat, AT_FDCWD, "tt/f", &st, 0), 0);
	EXPECT(st.st_atim.tv_sec, SANE_DATE);
	EXPECT(st.st_mtim.tv_sec, SANE_DATE + 100);
	CHECK(st.st_ctim.tv_sec > SANE_DATE + 100);
	/* UTIME_OMIT leaves a time alone, UTIME_NOW is the current one. */
	EXPECT(S4(SYS_utimensat, AT_FDCWD, "tt/f", now_omit, 0), 0);
	EXPECT(S4(SYS_newfstatat, AT_FDCWD, "tt/f", &st, 0), 0);
	CHECK(st.st_atim.tv_sec > SANE_DATE + 100);
	EXPECT(st.st_mtim.tv_sec, SANE_DATE + 100);
	/* A change of owner or mode moves only the change time. */
	EXPECT(S5(SYS_fchownat, AT_FDCWD, "tt/f", 0, 0, 0), 0);
	EXPECT(S3(SYS_fchmodat, AT_FDCWD, "tt/f", 0600), 0);
	EXPECT(S4(SYS_newfstatat, AT_FDCWD, "tt/f", &st, 0), 0);
	EXPECT(st.st_mtim.tv_sec, SANE_DATE + 100);
	/* A write moves the modification time, a new name its directory's. */
	EXPECT(S3(SYS_write, fd, "x", 1), 1);
	EXPECT(S4(SYS_newfstatat, AT_FDCWD, "tt/f", &st, 0), 0);
	CHECK(st.st_mtim.tv_sec > SANE_DATE + 100);
	EXPECT(S1(SYS_close, fd), 0);
	EXPECT(S4(SYS_utimensat, AT_FDCWD, "tt", set, 0), 0);
	EXPECT(S3(SYS_unlinkat, AT_FDCWD, "tt/f", 0), 0);
	EXPECT(S4(SYS_newfstatat, AT_FDCWD, "tt", &st, 0), 0);
	CHECK(st.st_mtim.tv_sec > SANE_DATE + 100);
	EXPECT(S2(SYS_umount2, "tt", 0), 0);
	return CONF_PASS;
}
