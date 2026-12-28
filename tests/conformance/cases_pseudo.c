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
#include <poll.h>
#include <sys/epoll.h>
#include <sys/inotify.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/statfs.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <termios.h>
#include <time.h>

#define TMPFS_MAGIC 0x01021994L
#define DEVPTS_MAGIC 0x1cd1L
#define DEVPTS_DIR "/tmp/conf_devpts"
/* linux/vt.h, which the C library does not carry. */
#define VT_OPENQRY 0x5600
#define VT_GETSTATE 0x5603
#define VT_ACTIVATE 0x5606
#define VT_WAITACTIVE 0x5607
#define MAX_NR_CONSOLES 63
#define VIRTIO_SCAN 16
#define VIRTIO_ID_INPUT "0x0012"
#define BUS_VIRTUAL_ 0x06
#define EVIOCGID_ 0x80084502UL
#define EVIOCGBIT_ABS_8 0x80084523UL	/* EVIOCGBIT(EV_ABS, 8) */
#define EVIOCGABS_X 0x80184540UL
#define EVIOCGABS_Y 0x80184541UL
#define EVIOCGREP_ 0x80084503UL
#define EVIOCSREP_ 0x40084503UL
#define EV_KEY_ 1
#define EV_REP_ 0x14
#define RTC_UIE_OFF_ 0x7004UL
#define RTC_RD_TIME_ 0x80247009UL
#define RTC_SET_TIME_ 0x4024700aUL
#define KEY_HELD_ 42	/* KEY_LEFTSHIFT: types nothing on the console */

struct vt_stat
{
	unsigned short v_active;
	unsigned short v_signal;
	unsigned short v_state;
};

#ifndef SEEK_DATA
#define SEEK_DATA 3
#define PTY_TIOCGPTN 0x80045430UL
#define PTY_TIOCSPTLCK 0x40045431UL
#define PTY_TIOCGPTPEER 0x5441UL
#define PTY_TIOCGSID 0x5429UL
#define PTY_TIOCPKT 0x5420UL
#define PTY_TIOCGPKT 0x80045438UL
#endif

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
void conf_mounts(void)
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

/*
 * Linux mount(2) stacks a second proc on /proc. umount2(MNT_DETACH) of that
 * top mount leaves the original /proc, so /proc/cmdline stays readable.
 * libselinux remounts proc and detaches it after loading policy.
 */
int fs_proc_overmount(void)
{
	char buf[32];
	long fd;
	long n;

	conf_mounts();
	EXPECT(S5(SYS_mount, "proc", "/proc", "proc", 0, 0), 0);
	OK(fd, S4(SYS_openat, AT_FDCWD, "/proc/cmdline", O_RDONLY, 0));
	n = S3(SYS_read, fd, buf, sizeof(buf));
	CHECK(n > 0);
	EXPECT(S1(SYS_close, fd), 0);
	EXPECT(S2(SYS_umount2, "/proc", 2), 0);
	OK(fd, S4(SYS_openat, AT_FDCWD, "/proc/cmdline", O_RDONLY, 0));
	n = S3(SYS_read, fd, buf, sizeof(buf));
	CHECK(n > 0);
	EXPECT(S1(SYS_close, fd), 0);
	return CONF_PASS;
}

/*
 * Linux mounts proc on any directory. systemd's mount namespace setup
 * mounts a fresh proc on /run/systemd/namespace-XXXXXX, then moves it
 * onto the staged /proc; EINVAL on the temporary path is 226/NAMESPACE.
 */
int fs_proc_mount_elsewhere(void)
{
	char buf[32];
	long fd;
	long n;

	conf_mounts();
	EXPECT(S3(SYS_mkdirat, AT_FDCWD, "pns", 0755), 0);
	EXPECT(S5(SYS_mount, "proc", "pns", "proc", 0, 0), 0);
	OK(fd, S4(SYS_openat, AT_FDCWD, "pns/cmdline", O_RDONLY, 0));
	n = S3(SYS_read, fd, buf, sizeof(buf));
	CHECK(n > 0);
	EXPECT(S1(SYS_close, fd), 0);
	EXPECT(S2(SYS_umount2, "pns", 2), 0);
	return CONF_PASS;
}

/*
 * Linux mounts sysfs on any directory. systemd PrivateNetwork mounts a
 * fresh sysfs on a temporary path, then moves it onto /sys; EINVAL on
 * that temporary path is 226/NAMESPACE for accounts-daemon and GDM.
 */
int fs_sysfs_mount_elsewhere(void)
{
	struct stat st;

	conf_mounts();
	EXPECT(S3(SYS_mkdirat, AT_FDCWD, "sns", 0755), 0);
	EXPECT(S5(SYS_mount, "sysfs", "sns", "sysfs", 0, 0), 0);
	EXPECT(S4(SYS_newfstatat, AT_FDCWD, "sns/kernel", &st, 0), 0);
	CHECK(S_ISDIR(st.st_mode));
	EXPECT(S2(SYS_umount2, "sns", 2), 0);
	return CONF_PASS;
}

#define CONF_MS_BIND_ 4096UL
#define CONF_MS_MOVE_ 8192UL
#define CONF_MS_REC_ 16384UL

/*
 * systemd-logind bind-mounts / onto the staging root, binds that root
 * onto itself (both MS_REC), mounts a fresh proc on a namespace path
 * and moves it onto the staged /proc. /proc/sys/kernel/domainname must
 * stay visible: ENOENT there is 226/NAMESPACE.
 */
int fs_proc_move_onto_staged(void)
{
	struct stat st;

	conf_mounts();
	(void)S3(SYS_mkdirat, AT_FDCWD, "/run", 0755);
	EXPECT(S3(SYS_mkdirat, AT_FDCWD, "/run/mr", 0755), 0);
	EXPECT(S3(SYS_mkdirat, AT_FDCWD, "/run/pns", 0755), 0);
	EXPECT(S5(SYS_mount, "/", "/run/mr", 0, CONF_MS_BIND_ | CONF_MS_REC_, 0),
	       0);
	EXPECT(S5(SYS_mount, "/run/mr", "/run/mr", 0,
		  CONF_MS_BIND_ | CONF_MS_REC_, 0), 0);
	EXPECT(S4(SYS_newfstatat, AT_FDCWD, "/run/mr/proc", &st, 0), 0);
	EXPECT(S4(SYS_newfstatat, AT_FDCWD,
		  "/run/mr/proc/sys/kernel/domainname", &st, 0), 0);
	EXPECT(S5(SYS_mount, "proc", "/run/pns", "proc", 0, 0), 0);
	EXPECT(S2(SYS_umount2, "/run/mr/proc", 2), 0);
	/* Linux keeps a /proc directory on the root; the bind shows it. */
	if (S4(SYS_newfstatat, AT_FDCWD, "/run/mr/proc", &st, 0) != 0)
		EXPECT(S3(SYS_mkdirat, AT_FDCWD, "/run/mr/proc", 0555), 0);
	EXPECT(S5(SYS_mount, "/run/pns", "/run/mr/proc", 0, CONF_MS_MOVE_, 0),
	       0);
	EXPECT(S4(SYS_newfstatat, AT_FDCWD,
		  "/run/mr/proc/sys/kernel/domainname", &st, 0), 0);
	EXPECT(S2(SYS_umount2, "/run/mr/proc", 2), 0);
	EXPECT(S2(SYS_umount2, "/run/mr", 2), 0);
	EXPECT(S2(SYS_umount2, "/run/mr", 2), 0);
	(void)S2(SYS_umount2, "/run/pns", 2);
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

static int vt_minor(long fd)
{
	struct stat st;

	if (S4(SYS_newfstatat, fd, "", &st, AT_EMPTY_PATH) != 0)
		return -1;
	return (unsigned long)st.st_rdev >> 8 == 4 ? (int)(st.st_rdev & 0xff)
						    : -1;
}

static long vt_lflag(long fd)
{
	struct termios t = {0};

	if (S3(SYS_ioctl, fd, TCGETS, &t) != 0)
		return -1;
	return (long)(t.c_lflag & ECHO);
}

/*
 * console_ioctl(2): /dev/tty<n> is virtual console n (Linux drivers/tty/vt,
 * major 4 minor n), a terminal of its own: its termios is not the next
 * one's. VT_GETSTATE has the bit of each one open, VT_OPENQRY answers one
 * nobody has, and after VT_ACTIVATE /dev/tty0 is the console activated.
 */
int tty_vt_consoles(void)
{
	struct vt_stat vs = {0};
	struct termios t = {0};
	int free_vt = 0;
	long getty[6];
	long tty2;
	long tty3;
	long tty0;
	int was;
	int i;

	conf_mounts();
	(void)S5(SYS_mount, "devtmpfs", "/dev", "devtmpfs", 0, 0);
	OK(tty2, S4(SYS_openat, AT_FDCWD, "/dev/tty2", O_RDWR | O_NOCTTY, 0));
	OK(tty3, S4(SYS_openat, AT_FDCWD, "/dev/tty3", O_RDWR | O_NOCTTY, 0));
	EXPECT(vt_minor(tty2), 2);
	EXPECT(vt_minor(tty3), 3);

	EXPECT(vt_lflag(tty3), ECHO);
	EXPECT(S3(SYS_ioctl, tty2, TCGETS, &t), 0);
	t.c_lflag &= ~(tcflag_t)ECHO;
	EXPECT(S3(SYS_ioctl, tty2, TCSETS, &t), 0);
	EXPECT(vt_lflag(tty2), 0);
	EXPECT(vt_lflag(tty3), ECHO);

	EXPECT(S3(SYS_ioctl, tty3, VT_GETSTATE, &vs), 0);
	EXPECT(vs.v_state & (1U << 2 | 1U << 3), 1U << 2 | 1U << 3);
	EXPECT(S3(SYS_ioctl, tty3, VT_OPENQRY, &free_vt), 0);
	CHECK(free_vt >= 1 && free_vt < 16 && !(vs.v_state & 1U << free_vt));
	/* With getty on tty1..tty6 a console is still free for X. */
	for (i = 0; i < 6; i++)
	{
		char path[] = "/dev/ttyN";

		path[8] = (char)('1' + i);
		OK(getty[i], S4(SYS_openat, AT_FDCWD, path, O_RDWR | O_NOCTTY, 0));
	}
	EXPECT(S3(SYS_ioctl, tty3, VT_OPENQRY, &free_vt), 0);
	CHECK(free_vt >= 7);
	for (i = 0; i < 6; i++)
		EXPECT(S1(SYS_close, getty[i]), 0);

	was = vs.v_active;
	EXPECT(S3(SYS_ioctl, tty2, VT_ACTIVATE, 2), 0);
	EXPECT(S3(SYS_ioctl, tty2, VT_WAITACTIVE, 2), 0);
	EXPECT(S3(SYS_ioctl, tty3, VT_GETSTATE, &vs), 0);
	EXPECT(vs.v_active, 2);
	OK(tty0, S4(SYS_openat, AT_FDCWD, "/dev/tty0", O_RDWR | O_NOCTTY, 0));
	EXPECT(vt_lflag(tty0), 0);
	EXPECT(S1(SYS_close, tty0), 0);
	EXPECT(S3(SYS_ioctl, tty2, VT_ACTIVATE, was), 0);
	EXPECT(S3(SYS_ioctl, tty2, VT_WAITACTIVE, was), 0);
	EXPECT(S3(SYS_ioctl, tty2, VT_ACTIVATE, MAX_NR_CONSOLES + 1), -ENXIO);

	t.c_lflag |= ECHO;
	EXPECT(S3(SYS_ioctl, tty2, TCSETS, &t), 0);
	EXPECT(S1(SYS_close, tty2), 0);
	EXPECT(S1(SYS_close, tty3), 0);
	return CONF_PASS;
}

/* Whether @s (@n bytes) holds @word. */
static int has_text(const char *s, long n, const char *word)
{
	long w = (long)rt_strlen(word);
	long i;

	for (i = 0; i + w <= n; i++)
	{
		if (rt_memeq(s + i, word, (size_t)w))
			return 1;
	}
	return 0;
}

/* Reads @path into @buf (NUL-terminated); its length or -errno. */
static long read_text(const char *path, char *buf, long cap)
{
	long fd = S4(SYS_openat, AT_FDCWD, path, O_RDONLY, 0);
	long n;

	if (fd < 0)
		return fd;
	n = S3(SYS_read, fd, buf, cap - 1);
	(void)S1(SYS_close, fd);
	if (n >= 0)
		buf[n] = '\0';
	return n;
}

/*
 * drivers/base/core.c device_add(): a class device is a directory under
 * /sys/devices (its parent's, or virtual/), /sys/class/<class>/<name> and
 * /sys/dev/char/<major>:<minor> are links to it, and it holds dev, uevent
 * and a subsystem link to its class. Xorg's fbdev reads the class link;
 * libudev the dev/char one.
 */
int fs_sys_class_device_links(void)
{
	char link[256];
	char text[256];
	long fd;
	long n;

	conf_mounts();
	/*
	 * A machine need not have a framebuffer: without one /dev/fb0 is
	 * missing or does not open (ENODEV, ENXIO); EACCES is a screen this
	 * user may not open.
	 */
	fd = S4(SYS_openat, AT_FDCWD, "/dev/fb0", O_RDONLY, 0);
	if (fd == -ENOENT || fd == -ENODEV || fd == -ENXIO)
		return CONF_TCONF;
	if (fd >= 0)
		(void)S1(SYS_close, fd);
	EXPECT(dev_is("/dev/fb0", S_IFCHR, 29, 0), 0);
	EXPECT(dir_type("/sys/class/graphics", "fb0"), DT_LNK);
	n = S4(SYS_readlinkat, AT_FDCWD, "/sys/class/graphics/fb0", link,
	       sizeof(link));
	CHECK(n > 13 && n < (long)sizeof(link));
	CHECK(rt_memeq(link, "../../devices/", 14));
	CHECK(rt_memeq(link + n - 13, "/graphics/fb0", 13));
	EXPECT(read_text("/sys/class/graphics/fb0/dev", text, sizeof(text)), 5);
	CHECK(rt_memeq(text, "29:0\n", 5));
	CHECK(same_file("/sys/class/graphics/fb0", "/sys/dev/char/29:0"));
	n = read_text("/sys/dev/char/29:0/uevent", text, sizeof(text));
	CHECK(n > 0);
	CHECK(has_text(text, n, "MAJOR=29\n"));
	CHECK(has_text(text, n, "MINOR=0\n"));
	CHECK(has_text(text, n, "DEVNAME=fb0\n"));
	n = S4(SYS_readlinkat, AT_FDCWD, "/sys/class/graphics/fb0/subsystem",
	       link, sizeof(link));
	CHECK(n > 15);
	CHECK(rt_memeq(link + n - 15, "/class/graphics", 15));
	/* A screen on a bus: its device's subsystem link names the bus. */
	n = S4(SYS_readlinkat, AT_FDCWD,
	       "/sys/class/graphics/fb0/device/subsystem", link, sizeof(link));
	CHECK(n > 7 && n < (long)sizeof(link));
	link[n] = '\0';
	CHECK(has_text(link, n, "../bus/"));
	CHECK(same_file("/sys/class/graphics/fb0/device/subsystem/devices",
			"/sys/bus/platform/devices") ||
	      !has_text(link, n, "/bus/platform"));
	return CONF_PASS;
}

/* "<major>:<minor>\n" of @maj and @min into @buf. */
static void devnum_text(char *buf, size_t cap, long maj, long min)
{
	buf[0] = '\0';
	rt_catn(buf, cap, maj);
	rt_cat(buf, cap, ":");
	rt_catn(buf, cap, min);
	rt_cat(buf, cap, "\n");
}

/*
 * /sys/class/tty/<name> of /dev/<name> as udev reads it: dev holds the
 * node's number, uevent its MAJOR, MINOR and DEVNAME. 0, or -1 on a miss.
 */
static int tty_class_entry(const char *name)
{
	char path[96];
	char want[48];
	char text[256];
	struct stat st;
	long maj;
	long min;
	long n;

	path[0] = '\0';
	rt_cat(path, sizeof(path), "/dev/");
	rt_cat(path, sizeof(path), name);
	if (S4(SYS_newfstatat, AT_FDCWD, path, &st, 0) != 0 || !S_ISCHR(st.st_mode))
		return -1;
	maj = (long)(st.st_rdev >> 8);
	min = (long)(st.st_rdev & 0xff);
	path[0] = '\0';
	rt_cat(path, sizeof(path), "/sys/class/tty/");
	rt_cat(path, sizeof(path), name);
	rt_cat(path, sizeof(path), "/dev");
	devnum_text(want, sizeof(want), maj, min);
	if (read_text(path, text, sizeof(text)) <= 0 || !rt_streq(text, want))
		return -1;
	path[0] = '\0';
	rt_cat(path, sizeof(path), "/sys/class/tty/");
	rt_cat(path, sizeof(path), name);
	rt_cat(path, sizeof(path), "/uevent");
	n = read_text(path, text, sizeof(text));
	if (n <= 0)
		return -1;
	want[0] = '\0';
	rt_cat(want, sizeof(want), "MAJOR=");
	rt_catn(want, sizeof(want), maj);
	rt_cat(want, sizeof(want), "\n");
	if (!has_text(text, n, want))
		return -1;
	want[0] = '\0';
	rt_cat(want, sizeof(want), "MINOR=");
	rt_catn(want, sizeof(want), min);
	rt_cat(want, sizeof(want), "\n");
	if (!has_text(text, n, want))
		return -1;
	want[0] = '\0';
	rt_cat(want, sizeof(want), "DEVNAME=");
	rt_cat(want, sizeof(want), name);
	rt_cat(want, sizeof(want), "\n");
	return has_text(text, n, want) ? 0 : -1;
}

/*
 * Linux tty_register_device() and the console's and vt's active files, as
 * systemd and udev read them: /sys/class/tty/<name> for tty, console, tty0,
 * each virtual console, ptmx and a serial port with a node; console/active
 * the terminals the kernel console writes to, each one of those, and
 * tty0/active the foreground virtual console.
 */
int fs_sys_class_tty(void)
{
	static const char *const fixed[] = { "tty", "console", "tty0", "ptmx", "tty1" };
	struct vt_stat vs = {0};
	char path[96];
	char text[256];
	char want[32];
	struct stat st;
	long vts = 0;
	long fd;
	long n;
	long i;

	conf_mounts();
	(void)S5(SYS_mount, "devtmpfs", "/dev", "devtmpfs", 0, 0);
	EXPECT(dev_is("/dev/tty", S_IFCHR, 5, 0), 0);
	EXPECT(dev_is("/dev/console", S_IFCHR, 5, 1), 0);
	EXPECT(dev_is("/dev/ptmx", S_IFCHR, 5, 2), 0);
	EXPECT(dev_is("/dev/tty0", S_IFCHR, 4, 0), 0);
	for (i = 0; i < (long)(sizeof(fixed) / sizeof(fixed[0])); i++)
		EXPECT(tty_class_entry(fixed[i]), 0);
	n = S4(SYS_readlinkat, AT_FDCWD, "/sys/class/tty/tty1", path, sizeof(path));
	CHECK(n >= 30 && n < (long)sizeof(path));
	CHECK(rt_memeq(path, "../../devices/virtual/tty/tty1", 30));
	/* A node of each virtual console and serial port, and an entry. */
	for (i = 1; i <= MAX_NR_CONSOLES; i++)
	{
		int node;
		int sys;

		path[0] = '\0';
		rt_cat(path, sizeof(path), "/dev/tty");
		rt_catn(path, sizeof(path), i);
		node = S4(SYS_newfstatat, AT_FDCWD, path, &st, 0) == 0;
		path[0] = '\0';
		rt_cat(path, sizeof(path), "/sys/class/tty/tty");
		rt_catn(path, sizeof(path), i);
		rt_cat(path, sizeof(path), "/dev");
		sys = S4(SYS_newfstatat, AT_FDCWD, path, &st, 0) == 0;
		CHECK(node == sys);
		vts += node;
	}
	rt_diag("ttyN", vts);
	if (S4(SYS_newfstatat, AT_FDCWD, "/dev/ttyS0", &st, 0) == 0)
		EXPECT(tty_class_entry("ttyS0"), 0);
	if (S4(SYS_newfstatat, AT_FDCWD, "/dev/ttyAMA0", &st, 0) == 0)
		EXPECT(tty_class_entry("ttyAMA0"), 0);

	/* Space-separated names ending in a newline, each a terminal. */
	n = read_text("/sys/class/tty/console/active", text, sizeof(text));
	CHECK(n > 1 && text[n - 1] == '\n');
	for (i = 0; i < n;)
	{
		long len = 0;
		long k;

		while (i + len < n && text[i + len] != ' ' && text[i + len] != '\n')
			len++;
		CHECK(len > 0 && len < 32);
		for (k = 0; k < len; k++)
			want[k] = text[i + k];
		want[len] = '\0';
		EXPECT(tty_class_entry(want), 0);
		i += len + 1;
	}

	OK(fd, S4(SYS_openat, AT_FDCWD, "/dev/tty0", O_RDONLY | O_NOCTTY, 0));
	EXPECT(S3(SYS_ioctl, fd, VT_GETSTATE, &vs), 0);
	EXPECT(S1(SYS_close, fd), 0);
	want[0] = '\0';
	rt_cat(want, sizeof(want), "tty");
	rt_catn(want, sizeof(want), vs.v_active);
	rt_cat(want, sizeof(want), "\n");
	EXPECT(read_text("/sys/class/tty/tty0/active", text, sizeof(text)),
	       (long)rt_strlen(want));
	CHECK(rt_streq(text, want));
	return CONF_PASS;
}

/*
 * Linux vt.c complete_change_console(): a VT switch calls
 * sysfs_notify(tty0, "active"). systemd-logind watches that file with
 * inotify and poll(POLLPRI); without the event the new session never
 * becomes Active and TakeDevice returns a paused DRM fd.
 */
int fs_sys_tty0_active_notify(void)
{
	struct vt_stat vs = {0};
	struct pollfd pfd;
	char text[32];
	char evbuf[256] __attribute__((aligned(8)));
	long tty;
	long active;
	long ifd;
	long wd;
	long n;
	int was;
	int other;
	struct timespec zero = {0, 0};
	struct timespec wait = {2, 0};

	conf_mounts();
	(void)S5(SYS_mount, "devtmpfs", "/dev", "devtmpfs", 0, 0);
	OK(tty, S4(SYS_openat, AT_FDCWD, "/dev/tty2", O_RDWR | O_NOCTTY, 0));
	EXPECT(S3(SYS_ioctl, tty, VT_GETSTATE, &vs), 0);
	was = vs.v_active;
	other = was == 2 ? 3 : 2;

	OK(active, S4(SYS_openat, AT_FDCWD, "/sys/class/tty/tty0/active",
		      O_RDONLY, 0));
	pfd.fd = (int)active;
	pfd.events = POLLPRI;
	pfd.revents = 0;
	EXPECT(S5(SYS_ppoll, &pfd, 1, &zero, 0, 8), 0);

	OK(ifd, S1(SYS_inotify_init1, IN_NONBLOCK | IN_CLOEXEC));
	OK(wd, S3(SYS_inotify_add_watch, ifd, "/sys/class/tty/tty0/active",
		  IN_MODIFY));
	CHECK(wd >= 1);

	EXPECT(S3(SYS_ioctl, tty, VT_ACTIVATE, other), 0);
	EXPECT(S3(SYS_ioctl, tty, VT_WAITACTIVE, other), 0);

	pfd.fd = (int)ifd;
	pfd.events = POLLIN;
	pfd.revents = 0;
	CHECK(S5(SYS_ppoll, &pfd, 1, &wait, 0, 8) > 0);
	n = S3(SYS_read, ifd, evbuf, sizeof(evbuf));
	CHECK(n >= (long)sizeof(struct inotify_event));
	CHECK(((const struct inotify_event *)evbuf)->mask & IN_MODIFY);

	pfd.fd = (int)active;
	pfd.events = POLLPRI;
	pfd.revents = 0;
	CHECK(S5(SYS_ppoll, &pfd, 1, &zero, 0, 8) > 0);
	CHECK(pfd.revents & POLLPRI);

	/* systemd-logind watches this fd with sd_event_add_io(..., 0). */
	{
		struct epoll_event ev = { .events = 0, .data.u64 = 1 };
		long ep;

		OK(ep, S1(SYS_epoll_create1, 0));
		EXPECT(S4(SYS_epoll_ctl, ep, EPOLL_CTL_ADD, active, &ev), 0);
		EXPECT(S6(SYS_epoll_pwait, ep, &ev, 1, 2000, 0, 8), 1);
		CHECK(ev.events & EPOLLERR);
		EXPECT(S1(SYS_close, ep), 0);
	}

	EXPECT(S3(SYS_lseek, active, 0, SEEK_SET), 0);
	n = S3(SYS_read, active, text, sizeof(text) - 1);
	CHECK(n > 1);
	text[n] = '\0';
	CHECK(text[3] == (char)('0' + other) && text[4] == '\n');

	EXPECT(S3(SYS_ioctl, tty, VT_ACTIVATE, was), 0);
	EXPECT(S3(SYS_ioctl, tty, VT_WAITACTIVE, was), 0);
	EXPECT(S1(SYS_close, ifd), 0);
	EXPECT(S1(SYS_close, active), 0);
	EXPECT(S1(SYS_close, tty), 0);
	return CONF_PASS;
}

/* The first serial port's node: ttyS0 (4:64), or ttyAMA0 (204:64) on a PL011. */
static const char *serial_port(void)
{
	struct stat st;

	if (S4(SYS_newfstatat, AT_FDCWD, "/dev/ttyS0", &st, 0) == 0)
		return dev_is("/dev/ttyS0", S_IFCHR, 4, 64) == 0 ? "/dev/ttyS0" : NULL;
	if (S4(SYS_newfstatat, AT_FDCWD, "/dev/ttyAMA0", &st, 0) == 0)
		return dev_is("/dev/ttyAMA0", S_IFCHR, 204, 64) == 0 ? "/dev/ttyAMA0" : NULL;
	return NULL;
}

/*
 * The serial console's port is a terminal (Linux serial_core): termios of
 * its own, the line discipline's read (nothing typed: EAGAIN), and no
 * session until one takes it.
 */
int tty_serial_port(void)
{
	struct termios t = {0};
	struct termios was = {0};
	const char *path;
	char byte;
	long fd;
	int pgrp;

	conf_mounts();
	(void)S5(SYS_mount, "devtmpfs", "/dev", "devtmpfs", 0, 0);
	path = serial_port();
	CHECK(path != NULL);
	OK(fd, S4(SYS_openat, AT_FDCWD, path, O_RDWR | O_NOCTTY | O_NONBLOCK, 0));
	EXPECT(S3(SYS_ioctl, fd, TCGETS, &was), 0);
	t = was;
	t.c_lflag ^= (tcflag_t)ECHO;
	EXPECT(S3(SYS_ioctl, fd, TCSETS, &t), 0);
	EXPECT(vt_lflag(fd), (long)(t.c_lflag & ECHO));
	EXPECT(S3(SYS_ioctl, fd, TCSETS, &was), 0);
	EXPECT(vt_lflag(fd), (long)(was.c_lflag & ECHO));
	EXPECT_ERR(S3(SYS_read, fd, &byte, 1), EAGAIN);
	EXPECT_ERR(S3(SYS_ioctl, fd, TIOCGPGRP, &pgrp), ENOTTY);
	EXPECT(S1(SYS_close, fd), 0);
	return CONF_PASS;
}

/*
 * /proc/consoles (Linux fs/proc/consoles.c): per console its terminal's
 * name padded to 20 columns, "RWU" ops, "(EC p a)" flags and the number;
 * the ones with a number are console/active's, in its order, and one is
 * /dev/console's (C). tty0's number is the foreground console's.
 */
int procfs_consoles(void)
{
	static char text[2048];
	struct vt_stat vs = {0};
	char active[256];
	char want[48];
	char name[32];
	long apos = 0;
	long alen;
	long consdev = 0;
	long n;
	long i;
	long fd;

	conf_mounts();
	(void)S5(SYS_mount, "devtmpfs", "/dev", "devtmpfs", 0, 0);
	fd = S4(SYS_openat, AT_FDCWD, "/dev/tty0", O_RDONLY | O_NOCTTY, 0);
	if (fd >= 0)
	{
		(void)S3(SYS_ioctl, fd, VT_GETSTATE, &vs);
		(void)S1(SYS_close, fd);
	}
	alen = read_text("/sys/class/tty/console/active", active, sizeof(active));
	CHECK(alen >= 0);
	n = read_text("/proc/consoles", text, sizeof(text));
	CHECK(n > 0 && text[n - 1] == '\n');
	for (i = 0; i < n;)
	{
		char *line = text + i;
		long len = 0;
		long k = 0;
		long j;

		while (line[len] != '\n')
			len++;
		CHECK(len >= 33);
		while (k < 20 && line[k] != ' ')
			k++;
		CHECK(k > 0 && k < (long)sizeof(name));
		for (j = 0; j < k; j++)
			name[j] = line[j];
		name[k] = '\0';
		for (; k < 20; k++)
			CHECK(line[k] == ' ');
		CHECK(line[20] == ' ');
		CHECK(line[21] == 'R' || line[21] == '-');
		CHECK(line[22] == 'W' || line[22] == '-');
		CHECK(line[23] == 'U' || line[23] == '-');
		CHECK(rt_memeq(line + 24, " (", 2) && line[32] == ')');
		CHECK(line[26] == 'E' || line[26] == ' ');
		CHECK(line[27] == 'C' || line[27] == ' ');
		consdev += line[27] == 'C';
		if (len > 33)
		{
			long a = 0;

			/* " %4d:%d", the terminal's number. */
			CHECK(line[33] == ' ');
			for (k = 34; k < len && line[k] == ' '; k++)
				;
			for (a = 0; a < len - k && a < (long)sizeof(want) - 2; a++)
				want[a] = line[k + a];
			want[a++] = '\n';
			want[a] = '\0';
			/* The next name of console/active. */
			for (a = 0; apos + a < alen && active[apos + a] != ' ' &&
				    active[apos + a] != '\n'; a++)
				;
			CHECK(a == (long)rt_strlen(name) && rt_memeq(active + apos, name, (size_t)a));
			apos += a + 1;
			if (rt_streq(name, "tty0"))
			{
				char fg[16];

				devnum_text(fg, sizeof(fg), 4, vs.v_active);
				CHECK(vs.v_active > 0 && rt_streq(want, fg));
			}
			else
			{
				char path[96];
				char dev[32];

				path[0] = '\0';
				rt_cat(path, sizeof(path), "/sys/class/tty/");
				rt_cat(path, sizeof(path), name);
				rt_cat(path, sizeof(path), "/dev");
				CHECK(read_text(path, dev, sizeof(dev)) > 0 && rt_streq(dev, want));
			}
		}
		i += len + 1;
	}
	CHECK(apos >= alen);
	EXPECT(consdev, 1);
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

/* A disk is bytes at any position: the write goes where the file is. */
int fs_dev_block(void)
{
	unsigned char *old = dev_buf + 4096;
	unsigned char *now = dev_buf + 8192;
	unsigned long size = 0;
	long at;
	long fd;
	int ro = 1;
	int i;

	conf_mounts();
	(void)S5(SYS_mount, "devtmpfs", "/dev", "devtmpfs", 0, 0);
	fd = S3(SYS_openat, AT_FDCWD, "/dev/hdb", O_RDWR);
	if (fd == -ENOENT)
		fd = S3(SYS_openat, AT_FDCWD, "/dev/vdb", O_RDWR);
	if (fd == -ENOENT || fd == -EACCES)
		return CONF_TCONF;
	CHECK(fd >= 0);
	EXPECT(S3(SYS_ioctl, fd, 0x80081272UL, &size), 0); /* BLKGETSIZE64 */
	CHECK(size >= 8192 && size % 512 == 0);
	EXPECT(S3(SYS_ioctl, fd, 0x125eUL, &ro), 0); /* BLKROGET */
	EXPECT(ro, 0);
	EXPECT_ERR(S3(SYS_ioctl, fd, 0x80081272UL, 8), EFAULT);
	EXPECT_ERR(S3(SYS_ioctl, fd, 0x4002UL, dev_buf), ENOTTY);
	EXPECT(S3(SYS_lseek, fd, 0, SEEK_END), (long)size);
	EXPECT(S3(SYS_read, fd, dev_buf, 16), 0);
	EXPECT_ERR(S3(SYS_write, fd, dev_buf, 16), ENOSPC);
	EXPECT_ERR(S3(SYS_lseek, fd, (long)size + 1, SEEK_SET), EINVAL);

	/* 1000 bytes across three sectors near the end. */
	at = (long)size - 4096;
	EXPECT(S4(SYS_pread64, fd, dev_buf, 512, 0), 512);
	EXPECT(S4(SYS_pread64, fd, old, 4096, at), 4096);
	for (i = 0; i < 1000; i++)
		now[i] = (unsigned char)(old[500 + i] ^ 0xa5);
	EXPECT(S3(SYS_lseek, fd, at + 500, SEEK_SET), at + 500);
	EXPECT(S3(SYS_write, fd, now, 1000), 1000);
	EXPECT(S3(SYS_lseek, fd, 0, SEEK_CUR), at + 1500);
	EXPECT(S4(SYS_pread64, fd, now + 4096, 4096, at), 4096);
	EXPECT(S4(SYS_pwrite64, fd, old, 4096, at), 4096);
	EXPECT(S1(SYS_fsync, fd), 0);
	CHECK(rt_memeq(now + 4096, old, 500));
	CHECK(rt_memeq(now + 4096 + 500, now, 1000));
	CHECK(rt_memeq(now + 4096 + 1500, old + 1500, 4096 - 1500));
	/* The start of the disk is what it was. */
	EXPECT(S4(SYS_pread64, fd, now, 512, 0), 512);
	CHECK(rt_memeq(now, dev_buf, 512));
	EXPECT(S1(SYS_close, fd), 0);
	return CONF_PASS;
}

/*
 * A uinput device with one button: what is written to it is read from its
 * event node, and once it is destroyed the node's reader is hung up.
 */
int fs_dev_input(void)
{
	struct { unsigned short id[4]; char name[80]; unsigned int ff; } setup;
	struct { long sec, usec; unsigned short type, code; int value; } ev[2];
	struct timespec now = { 0, 0 };
	struct pollfd pfd;
	char path[] = "/dev/input/event0";
	char name[80];
	long ui;
	long fd = -1;
	int i;

	conf_mounts();
	(void)S5(SYS_mount, "devtmpfs", "/dev", "devtmpfs", 0, 0);
	ui = S3(SYS_openat, AT_FDCWD, "/dev/uinput", O_RDWR | O_NONBLOCK);
	if (ui == -ENOENT || ui == -EACCES)
		return CONF_TCONF;
	CHECK(ui >= 0);
	rt_fill(&setup, 0, sizeof(setup));
	rt_fill(ev, 0, sizeof(ev));
	rt_copy(setup.name, "conf button", sizeof("conf button"));
	EXPECT_ERR(S3(SYS_write, ui, ev, sizeof(ev)), EINVAL);
	EXPECT(S3(SYS_ioctl, ui, 0x40045564UL, 1), 0);	/* UI_SET_EVBIT */
	EXPECT(S3(SYS_ioctl, ui, 0x40045565UL, 0x100), 0); /* BTN_0 */
	EXPECT(S3(SYS_ioctl, ui, 0x405c5503UL, &setup), 0); /* UI_DEV_SETUP */
	EXPECT(S3(SYS_ioctl, ui, 0x5501UL, 0), 0);	/* UI_DEV_CREATE */
	for (i = 0; i < 10 && fd < 0; i++)
	{
		path[sizeof(path) - 2] = (char)('0' + i);
		fd = S3(SYS_openat, AT_FDCWD, path, O_RDWR | O_NONBLOCK);
		if (fd < 0)
			continue;
		rt_fill(name, 0, sizeof(name));
		(void)S3(SYS_ioctl, fd, 0x80504506UL, name); /* EVIOCGNAME */
		if (rt_memeq(name, "conf button", 12))
			break;
		S1(SYS_close, fd);
		fd = -1;
	}
	CHECK(fd >= 0);
	pfd.fd = (int)fd;
	pfd.events = POLLIN | POLLOUT;
	EXPECT(S5(SYS_ppoll, &pfd, 1, &now, 0, 0), 1);
	EXPECT(pfd.revents, POLLOUT);
	EXPECT_ERR(S3(SYS_read, fd, ev, sizeof(ev)), EAGAIN);
	EXPECT_ERR(S3(SYS_read, fd, ev, 8), EINVAL);
	ev[0].type = 1;
	ev[0].code = 0x100;
	ev[0].value = 1;
	EXPECT(S3(SYS_write, ui, ev, sizeof(ev)), sizeof(ev));
	rt_fill(ev, 0, sizeof(ev));
	EXPECT(S3(SYS_read, fd, ev, sizeof(ev)), sizeof(ev));
	EXPECT(ev[0].code, 0x100);
	EXPECT(ev[0].value, 1);
	CHECK(ev[0].sec > 0 || ev[0].usec > 0);
	EXPECT_ERR(S3(SYS_lseek, fd, 0, SEEK_SET), ESPIPE);

	EXPECT(S3(SYS_ioctl, ui, 0x5502UL, 0), 0);	/* UI_DEV_DESTROY */
	EXPECT(S5(SYS_ppoll, &pfd, 1, &now, 0, 0), 1);
	EXPECT(pfd.revents, POLLHUP | POLLERR);
	EXPECT_ERR(S3(SYS_read, fd, ev, sizeof(ev)), ENODEV);
	EXPECT_ERR(S3(SYS_write, fd, ev, sizeof(ev)), ENODEV);
	EXPECT_ERR(S3(SYS_openat, AT_FDCWD, path, O_RDONLY), ENOENT);
	EXPECT(S1(SYS_close, fd), 0);
	EXPECT(S1(SYS_close, ui), 0);
	return CONF_PASS;
}

int conf_virtio_has_device(const char *id)
{
	char path[64], buf[16];
	long fd, n;
	int i;

	for (i = 0; i < VIRTIO_SCAN; i++)
	{
		path[0] = 0;
		rt_cat(path, sizeof(path), "/sys/bus/virtio/devices/virtio");
		rt_catn(path, sizeof(path), i);
		rt_cat(path, sizeof(path), "/device");
		fd = S3(SYS_openat, AT_FDCWD, path, O_RDONLY);
		if (fd < 0)
			continue;
		rt_fill(buf, 0, sizeof(buf));
		n = S3(SYS_read, fd, buf, sizeof(buf) - 1);
		S1(SYS_close, fd);
		if (n > 0 && rt_memeq(buf, id, rt_strlen(id)))
			return 1;
	}
	return 0;
}

/*
 * A virtio tablet (QEMU virtio-tablet) is an evdev device with absolute
 * X and Y over the device's own range, on BUS_VIRTUAL: what lets a
 * display server place the pointer where the host's is, without a grab.
 */
int fs_dev_input_virtio_tablet(void)
{
	struct { int value, min, max, fuzz, flat, res; } abs;
	unsigned short id[4];
	unsigned char absbits[8];
	char path[] = "/dev/input/event0";
	long fd;
	int i, found = 0;

	conf_mounts();
	(void)S5(SYS_mount, "devtmpfs", "/dev", "devtmpfs", 0, 0);
	if (!conf_virtio_has_device(VIRTIO_ID_INPUT))
		return CONF_TCONF;
	for (i = 0; i < 10 && !found; i++)
	{
		path[sizeof(path) - 2] = (char)('0' + i);
		fd = S3(SYS_openat, AT_FDCWD, path, O_RDONLY | O_NONBLOCK);
		if (fd < 0)
			continue;
		rt_fill(id, 0, sizeof(id));
		rt_fill(absbits, 0, sizeof(absbits));
		if (S3(SYS_ioctl, fd, EVIOCGID_, id) == 0 && id[0] == BUS_VIRTUAL_ &&
		    S3(SYS_ioctl, fd, EVIOCGBIT_ABS_8, absbits) >= 1 && (absbits[0] & 3) == 3)
		{
			rt_fill(&abs, 0, sizeof(abs));
			EXPECT(S3(SYS_ioctl, fd, EVIOCGABS_X, &abs), 0);
			CHECK(abs.max > abs.min);
			rt_fill(&abs, 0, sizeof(abs));
			EXPECT(S3(SYS_ioctl, fd, EVIOCGABS_Y, &abs), 0);
			CHECK(abs.max > abs.min);
			found = 1;
		}
		S1(SYS_close, fd);
	}
	CHECK(found);
	return CONF_PASS;
}

/* The uinput-made event node called @want, opened O_RDWR|O_NONBLOCK, or -1. */
static long uinput_node(const char *want, size_t len)
{
	char path[] = "/dev/input/event0";
	char name[80];
	long fd;
	int i;

	for (i = 0; i < 10; i++)
	{
		path[sizeof(path) - 2] = (char)('0' + i);
		fd = S3(SYS_openat, AT_FDCWD, path, O_RDWR | O_NONBLOCK);
		if (fd < 0)
			continue;
		rt_fill(name, 0, sizeof(name));
		(void)S3(SYS_ioctl, fd, 0x80504506UL, name); /* EVIOCGNAME */
		if (rt_memeq(name, want, len))
			return fd;
		S1(SYS_close, fd);
	}
	return -1;
}

/*
 * EV_REP (Linux input_register_device(), evdev EVIOCGREP/EVIOCSREP): a
 * device that repeats and set no rate gets 250/33 ms and the core
 * repeats its held key (value 2) until it is released. libevdev reads
 * EVIOCGREP of every such device and libinput drops the device when it
 * fails: a virtio keyboard typed nothing in X.
 */
int fs_dev_input_autorepeat(void)
{
	struct { unsigned short id[4]; char name[80]; unsigned int ff; } setup;
	struct { long sec, usec; unsigned short type, code; int value; } ev[16];
	unsigned int rep[2];
	long ui, fd, n;
	int i, repeats = 0, after = 0;

	conf_mounts();
	(void)S5(SYS_mount, "devtmpfs", "/dev", "devtmpfs", 0, 0);
	ui = S3(SYS_openat, AT_FDCWD, "/dev/uinput", O_RDWR | O_NONBLOCK);
	if (ui == -ENOENT || ui == -EACCES)
		return CONF_TCONF;
	CHECK(ui >= 0);
	rt_fill(&setup, 0, sizeof(setup));
	rt_copy(setup.name, "conf repeat", sizeof("conf repeat"));
	EXPECT(S3(SYS_ioctl, ui, 0x40045564UL, EV_KEY_), 0);	/* UI_SET_EVBIT */
	EXPECT(S3(SYS_ioctl, ui, 0x40045564UL, EV_REP_), 0);
	EXPECT(S3(SYS_ioctl, ui, 0x40045565UL, KEY_HELD_), 0);	/* UI_SET_KEYBIT */
	EXPECT(S3(SYS_ioctl, ui, 0x405c5503UL, &setup), 0);	/* UI_DEV_SETUP */
	EXPECT(S3(SYS_ioctl, ui, 0x5501UL, 0), 0);		/* UI_DEV_CREATE */
	fd = uinput_node("conf repeat", 12);
	CHECK(fd >= 0);
	rep[0] = rep[1] = 0;
	EXPECT(S3(SYS_ioctl, fd, EVIOCGREP_, rep), 0);
	CHECK(rep[0] == 250 && rep[1] == 33);
	rep[0] = 100;
	rep[1] = 20;
	EXPECT(S3(SYS_ioctl, fd, EVIOCSREP_, rep), 0);
	rep[0] = rep[1] = 0;
	EXPECT(S3(SYS_ioctl, fd, EVIOCGREP_, rep), 0);
	CHECK(rep[0] == 100 && rep[1] == 20);
	/* Hold the key for 300 ms: the core repeats it; released, it stops. */
	rt_fill(ev, 0, sizeof(ev));
	ev[0].type = EV_KEY_;
	ev[0].code = KEY_HELD_;
	ev[0].value = 1;
	EXPECT(S3(SYS_write, ui, ev, 2 * sizeof(ev[0])), 2 * (long)sizeof(ev[0]));
	rt_sleep_ms(300);
	ev[0].value = 0;
	EXPECT(S3(SYS_write, ui, ev, 2 * sizeof(ev[0])), 2 * (long)sizeof(ev[0]));
	while ((n = S3(SYS_read, fd, ev, sizeof(ev))) > 0)
		for (i = 0; i < n / (long)sizeof(ev[0]); i++)
			repeats += ev[i].type == EV_KEY_ && ev[i].value == 2;
	CHECK(repeats >= 3);
	rt_sleep_ms(150);
	while ((n = S3(SYS_read, fd, ev, sizeof(ev))) > 0)
		for (i = 0; i < n / (long)sizeof(ev[0]); i++)
			after += ev[i].type == EV_KEY_;
	EXPECT(after, 0);
	EXPECT(S1(SYS_close, fd), 0);
	EXPECT(S3(SYS_ioctl, ui, 0x5502UL, 0), 0);		/* UI_DEV_DESTROY */

	/* A device that does not repeat has no rate. */
	rt_copy(setup.name, "conf norep", sizeof("conf norep"));
	EXPECT(S3(SYS_ioctl, ui, 0x405c5503UL, &setup), 0);
	EXPECT(S3(SYS_ioctl, ui, 0x5501UL, 0), 0);
	fd = uinput_node("conf norep", 11);
	CHECK(fd >= 0);
	EXPECT_ERR(S3(SYS_ioctl, fd, EVIOCGREP_, rep), ENOSYS);
	EXPECT(S1(SYS_close, fd), 0);
	EXPECT(S1(SYS_close, ui), 0);
	return CONF_PASS;
}

/*
 * The uinput setup from before UI_DEV_SETUP: a write of one struct
 * uinput_user_dev with the name and the absolute ranges, as spice-vdagentd
 * makes its tablet (Linux uinput_setup_device_legacy()).
 */
int fs_dev_uinput_legacy_setup(void)
{
	static struct
	{
		char name[80];
		unsigned short id[4];
		unsigned int ff;
		int max[64], min[64], fuzz[64], flat[64];
	} dev;
	struct { int value, min, max, fuzz, flat, res; } abs;
	long ui, fd;

	conf_mounts();
	ui = S3(SYS_openat, AT_FDCWD, "/dev/uinput", O_RDWR | O_NONBLOCK);
	if (ui == -ENOENT || ui == -EACCES)
		return CONF_TCONF;
	CHECK(ui >= 0);
	rt_fill(&dev, 0, sizeof(dev));
	dev.max[0] = 1279;
	EXPECT_ERR(S3(SYS_write, ui, &dev, sizeof(dev)), EINVAL);	/* no name */
	rt_copy(dev.name, "conf legacy", sizeof("conf legacy"));
	EXPECT_ERR(S3(SYS_write, ui, &dev, sizeof(dev) - 4), EINVAL);
	EXPECT_ERR(S3(SYS_write, ui, 8, sizeof(dev)), EFAULT);
	EXPECT_ERR(S3(SYS_ioctl, ui, 0x5501UL, 0), EINVAL);		/* UI_DEV_CREATE */
	EXPECT(S3(SYS_write, ui, &dev, sizeof(dev)), (long)sizeof(dev));
	EXPECT(S3(SYS_ioctl, ui, 0x40045564UL, 3), 0);		/* UI_SET_EVBIT, EV_ABS */
	EXPECT(S3(SYS_ioctl, ui, 0x40045567UL, 0), 0);		/* UI_SET_ABSBIT, ABS_X */
	/* The ranges of the axes it has are checked. */
	dev.min[0] = 2000;
	EXPECT_ERR(S3(SYS_write, ui, &dev, sizeof(dev)), EINVAL);
	dev.min[0] = 5;
	EXPECT(S3(SYS_write, ui, &dev, sizeof(dev)), (long)sizeof(dev));
	EXPECT(S3(SYS_ioctl, ui, 0x5501UL, 0), 0);
	fd = uinput_node("conf legacy", 12);
	CHECK(fd >= 0);
	EXPECT(S3(SYS_ioctl, fd, EVIOCGABS_X, &abs), 0);
	EXPECT(abs.min, 5);
	EXPECT(abs.max, 1279);
	EXPECT(S1(SYS_close, fd), 0);
	EXPECT(S1(SYS_close, ui), 0);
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

/* @text is in the @len bytes at @buf. */
static int buf_has(const unsigned char *buf, long len, const char *text)
{
	long n = 0;
	long i;

	while (text[n])
		n++;
	for (i = 0; i + n <= len; i++)
	{
		if (rt_memeq(buf + i, text, (size_t)n))
			return 1;
	}
	return 0;
}

/* The record of /dev/kmsg with @text, reading from the position of @fd. */
static long kmsg_find(long fd, const char *text, long tries)
{
	while (tries-- > 0)
	{
		long n = S3(SYS_read, fd, dev_buf, sizeof(dev_buf));

		if (n < 0 && n != -EPIPE)
			return n;
		if (n > 0 && buf_has(dev_buf, n, text))
			return n;
	}
	return -ETIMEDOUT;
}

/* dev-kmsg: a record per read, a position per open. */
int fs_dev_kmsg(void)
{
	struct pollfd pfd = { .events = POLLIN };
	const struct timespec no_wait = { 0 };
	int status;
	long other;
	long pid;
	long fd;
	long n;

	conf_mounts();
	(void)S5(SYS_mount, "devtmpfs", "/dev", "devtmpfs", 0, 0);
	if (S3(SYS_openat, AT_FDCWD, "/dev/kmsg", O_RDWR) == -EACCES)
		return CONF_TCONF;
	OK(fd, S3(SYS_openat, AT_FDCWD, "/dev/kmsg", O_RDWR | O_NONBLOCK));
	OK(other, S3(SYS_openat, AT_FDCWD, "/dev/kmsg", O_RDWR));
	/* The log starts with what the kernel said at boot: "pri,seq,..." */
	OK(n, S3(SYS_read, fd, dev_buf, sizeof(dev_buf)));
	CHECK(dev_buf[0] >= '0' && dev_buf[0] <= '9');
	CHECK(buf_has(dev_buf, n, ";") && dev_buf[n - 1] == '\n');
	EXPECT_ERR(S3(SYS_lseek, fd, 1, SEEK_SET), ESPIPE);
	EXPECT_ERR(S3(SYS_lseek, fd, 0, SEEK_CUR), EINVAL);

	EXPECT(S3(SYS_lseek, fd, 0, SEEK_END), 0);
	EXPECT(S3(SYS_lseek, other, 0, SEEK_END), 0);
	EXPECT(S3(SYS_write, fd, "<30>conf-kmsg one\n", 18), 18);
	EXPECT_ERR(S3(SYS_read, other, dev_buf, 4), EINVAL);
	OK(n, kmsg_find(fd, "-;conf-kmsg one\n", 50));
	CHECK(rt_memeq(dev_buf, "30,", 3));
	/* The other open has not moved. Facility 0 is the kernel's. */
	OK(n, kmsg_find(other, "-;conf-kmsg one\n", 50));
	EXPECT(S3(SYS_write, fd, "<5>conf-kmsg two", 16), 16);
	OK(n, kmsg_find(other, "-;conf-kmsg two\n", 50));
	CHECK(rt_memeq(dev_buf, "13,", 3));

	/* A reader at the end sleeps until the next record. */
	OK(pid, rt_fork());
	if (pid == 0)
	{
		(void)S3(SYS_lseek, other, 0, SEEK_END);
		(void)S3(SYS_write, fd, "conf-kmsg ready", 15);
		rt_exit(kmsg_find(other, "conf-kmsg wake", 1000) > 0 ? 0 : 1);
	}
	OK(n, S3(SYS_lseek, fd, 0, SEEK_DATA));
	for (n = 0; n < 500 && S3(SYS_wait4, pid, &status, WNOHANG) == 0; n++)
	{
		rt_sleep_ms(10);
		EXPECT(S3(SYS_write, fd, "conf-kmsg wake", 14), 14);
	}
	CHECK(n < 500);
	EXPECT(status, 0);
	pfd.fd = (int)fd;
	EXPECT(S5(SYS_ppoll, &pfd, 1, &no_wait, 0, 8), 1);
	CHECK(pfd.revents & POLLIN);
	EXPECT(S1(SYS_close, other), 0);
	EXPECT(S1(SYS_close, fd), 0);
	return CONF_PASS;
}

/* syslog(2): levels, clear, the destructive read and who may use it. */
int proc_syslog(void)
{
	int status;
	long size;
	long pid;
	long fd;
	long n;

	conf_mounts();
	(void)S5(SYS_mount, "devtmpfs", "/dev", "devtmpfs", 0, 0);
	fd = S3(SYS_openat, AT_FDCWD, "/dev/kmsg", O_WRONLY);
	if (fd == -EACCES)
		return CONF_TCONF;
	CHECK(fd >= 0);
	OK(size, S3(SYS_syslog, 10, 0, 0));
	CHECK(size > 0);
	EXPECT_ERR(S3(SYS_syslog, 11, 0, 0), EINVAL);
	EXPECT_ERR(S3(SYS_syslog, 3, 0, 16), EINVAL);
	EXPECT_ERR(S3(SYS_syslog, 3, dev_buf, -1), EINVAL);
	EXPECT_ERR(S3(SYS_syslog, 8, 0, 9), EINVAL);

	/* The newest lines are the ones that fit. */
	EXPECT(S3(SYS_write, fd, "<30>conf-syslog one", 19), 19);
	OK(n, S3(SYS_syslog, 3, dev_buf, sizeof(dev_buf)));
	CHECK(dev_buf[0] == '<' && buf_has(dev_buf, n, "<30>["));
	CHECK(buf_has(dev_buf, n, "] conf-syslog one\n"));
	OK(n, S3(SYS_syslog, 3, dev_buf, 200));
	CHECK(n <= 200 && buf_has(dev_buf, n, "conf-syslog one\n"));

	/* CLEAR hides what came before from READ_ALL. */
	EXPECT(S3(SYS_syslog, 5, 0, 0), 0);
	OK(n, S3(SYS_syslog, 3, dev_buf, sizeof(dev_buf)));
	CHECK(!buf_has(dev_buf, n, "conf-syslog one"));

	/* READ takes every line once, and tells how much is left. */
	EXPECT(S3(SYS_write, fd, "conf-syslog two", 15), 15);
	OK(n, S3(SYS_syslog, 9, 0, 0));
	CHECK(n > 0);
	for (size = 0; S3(SYS_syslog, 9, 0, 0) > 0 && size < 4096; size++)
	{
		OK(n, S3(SYS_syslog, 2, dev_buf, 700));
		CHECK(n > 0 && n <= 700);
	}
	CHECK(size < 4096);

	OK(pid, rt_fork());
	if (pid == 0)
	{
		if (S3(SYS_setresuid, 1000, 1000, 1000) != 0)
			rt_exit(1);
		rt_exit(S3(SYS_syslog, 5, 0, 0) == -EPERM &&
			S3(SYS_syslog, 2, dev_buf, 16) == -EPERM ? 0 : 2);
	}
	EXPECT(conf_child_status(pid, &status, 5000), pid);
	EXPECT(status, 0);
	EXPECT(S1(SYS_close, fd), 0);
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

/*
 * A session leader opens a pty the way a terminal emulator does
 * (posix_openpt(3), unlockpt(3), then TIOCGPTPEER or ptsname(3) and open):
 * the slave opens without O_NOCTTY and becomes the session's controlling
 * terminal (Linux tty_open_proc_set_tty()). In packet mode (TIOCPKT) a
 * master read starts with the TIOCPKT_DATA status byte.
 */
int pty_open_slave_as_ctty(void)
{
	char name[32] = "/dev/pts/";
	int status = 0;
	long pid;

	OK(pid, rt_fork());
	if (pid == 0)
	{
		int unlock = 0;
		int n = -1;
		int sid = 0;
		long m;
		long s;

		if (S0(SYS_setsid) < 0)
			rt_exit(2);
		m = S4(SYS_openat, AT_FDCWD, "/dev/ptmx",
		       O_RDWR | O_NOCTTY | O_CLOEXEC, 0);
		if (m < 0)
			rt_exit(3);
		if (S3(SYS_ioctl, m, PTY_TIOCSPTLCK, &unlock) != 0 ||
		    S3(SYS_ioctl, m, PTY_TIOCGPTN, &n) != 0 || n < 0)
			rt_exit(4);
		s = S3(SYS_ioctl, m, PTY_TIOCGPTPEER, O_RDWR | O_NOCTTY);
		if (s < 0)
			rt_exit(5);
		(void)S1(SYS_close, s);
		rt_catn(name, sizeof(name), n);
		s = S4(SYS_openat, AT_FDCWD, name, O_RDWR, 0);
		if (s < 0)
			rt_exit(6);
		if (S3(SYS_ioctl, s, PTY_TIOCGSID, &sid) != 0 ||
		    sid != (int)S0(SYS_getpid))
			rt_exit(7);
		{
			int on = 1;
			int got = 0;
			char buf[4] = { 1, 0, 0, 0 };

			if (S3(SYS_ioctl, m, PTY_TIOCPKT, &on) != 0 ||
			    S3(SYS_ioctl, m, PTY_TIOCGPKT, &got) != 0 || got != 1)
				rt_exit(8);
			if (S3(SYS_write, s, "x", 1) != 1)
				rt_exit(9);
			if (S3(SYS_read, m, buf, sizeof(buf)) != 2 ||
			    buf[0] != 0 || buf[1] != 'x')
				rt_exit(10);
		}
		rt_exit(0);
	}
	EXPECT(conf_child_status(pid, &status, 5000L), pid);
	EXPECT(status, 0);
	return CONF_PASS;
}

/*
 * mount(2) of devpts, as any Linux init does on /dev/pts: its directory
 * holds ptmx (character 5,2) and statfs(2) says devpts.
 */
int pty_devpts_mount(void)
{
	struct statfs sf;
	struct stat st;

	(void)S3(SYS_mkdirat, AT_FDCWD, DEVPTS_DIR, 0755);
	EXPECT(S5(SYS_mount, "devpts", DEVPTS_DIR, "devpts", 0,
		  "mode=0620,ptmxmode=0666"), 0);
	EXPECT(S4(SYS_newfstatat, AT_FDCWD, DEVPTS_DIR "/ptmx", &st, 0), 0);
	CHECK(S_ISCHR(st.st_mode) && st.st_rdev == ((5UL << 8) | 2UL));
	EXPECT(S2(SYS_statfs, DEVPTS_DIR, &sf), 0);
	EXPECT((long)sf.f_type, DEVPTS_MAGIC);
	EXPECT(S2(SYS_umount2, DEVPTS_DIR, 0), 0);
	(void)S3(SYS_unlinkat, AT_FDCWD, DEVPTS_DIR, AT_REMOVEDIR);
	return CONF_PASS;
}

/* Every init mounts a tmpfs on /dev/shm itself (Linux leaves it to them). */
int shm_dev_shm_mount(void)
{
	struct statfs sf;

	EXPECT(S5(SYS_mount, "tmpfs", "/dev/shm", "tmpfs", 0, "mode=1777"), 0);
	EXPECT(S2(SYS_statfs, "/dev/shm", &sf), 0);
	EXPECT((long)sf.f_type, TMPFS_MAGIC);
	EXPECT(S2(SYS_umount2, "/dev/shm", 0), 0);
	return CONF_PASS;
}

struct rtc_tm
{
	int sec, min, hour, mday, mon, year, wday, yday, isdst;
};

/* Seconds of the day; the case moves the date only. */
static long rtc_tm_secs(const struct rtc_tm *tm)
{
	return tm->hour * 3600L + tm->min * 60L + tm->sec;
}

/* /dev/rtc0, the battery clock, as hwclock(8) uses it. */
int fs_dev_rtc(void)
{
	struct rtc_tm tm, set, back;
	long ts[2];
	long fd, ret, diff;
	char c;

	conf_mounts();
	fd = S3(SYS_openat, AT_FDCWD, "/dev/rtc0", O_RDONLY | O_NONBLOCK);
	if (fd == -ENOENT)
		return CONF_TCONF;
	CHECK(fd >= 0);
	/* One program at a time. */
	EXPECT_ERR(S3(SYS_openat, AT_FDCWD, "/dev/rtc0", O_RDONLY), EBUSY);
	EXPECT_ERR(S3(SYS_ioctl, fd, RTC_RD_TIME_, 8), EFAULT);
	EXPECT(S3(SYS_ioctl, fd, RTC_RD_TIME_, &tm), 0);
	EXPECT(S2(SYS_clock_gettime, 0, ts), 0);
	diff = (ts[0] % 86400) - rtc_tm_secs(&tm);
	CHECK((diff >= -5 && diff <= 5) || diff < -86390 || diff > 86390);
	CHECK(tm.year >= 120 && tm.mon >= 0 && tm.mon < 12);
	CHECK(tm.mday >= 1 && tm.mday <= 31);
	CHECK(tm.wday == (ts[0] / 86400 + 4) % 7 || diff < -5 || diff > 5);
	EXPECT(S3(SYS_ioctl, fd, RTC_UIE_OFF_, 0), 0);
	/* No interrupt came. */
	EXPECT_ERR(S3(SYS_read, fd, &c, 8), EAGAIN);

	set = tm;
	set.mon = 12;
	EXPECT_ERR(S3(SYS_ioctl, fd, RTC_SET_TIME_, &set), EINVAL);
	set = tm;
	set.year = 123;
	set.mon = 1;
	set.mday = 29;
	EXPECT_ERR(S3(SYS_ioctl, fd, RTC_SET_TIME_, &set), EINVAL);
	/* 2024-02-29 is a Thursday, the 60th day of its year. */
	set.year = 124;
	ret = S3(SYS_ioctl, fd, RTC_SET_TIME_, &set);
	if (ret == -EINVAL)
	{
		/* A clock that is not this machine's to set. */
		EXPECT(S1(SYS_close, fd), 0);
		return CONF_PASS;
	}
	CHECK(ret == 0);
	ret = S3(SYS_ioctl, fd, RTC_RD_TIME_, &back);
	EXPECT(S3(SYS_ioctl, fd, RTC_SET_TIME_, &tm), 0);
	CHECK(ret == 0);
	diff = rtc_tm_secs(&back) - rtc_tm_secs(&set);
	if (diff >= 0)
	{
		CHECK(diff <= 5);
		CHECK(back.year == 124 && back.mon == 1 && back.mday == 29);
		CHECK(back.wday == 4 && back.yday == 59);
	}
	EXPECT(S1(SYS_close, fd), 0);
	fd = S3(SYS_openat, AT_FDCWD, "/dev/rtc0", O_RDONLY);
	CHECK(fd >= 0);
	EXPECT(S1(SYS_close, fd), 0);
	return CONF_PASS;
}
