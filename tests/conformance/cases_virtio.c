/* SPDX-License-Identifier: GPL-3.0-only */
/**
 * IR0 Kernel — Core system software
 * Copyright (C) 2026  Iván Rodriguez
 *
 * File: cases_virtio.c
 * Description: virtio-serial ports (Linux drivers/char/virtio_console.c) as
 *              an agent of the host opens them. The runner gives the guest
 *              one device with three ports: 1 and 2 are the two ends of one
 *              host socket, so what goes out of one to the host comes back
 *              from the host by the other; nobody is connected to 3.
 */

#include "conf.h"

#include <fcntl.h>
#include <poll.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/sysmacros.h>
#include <sys/wait.h>
#include <time.h>

#define VIRTIO_ID_CONSOLE "0x0003"

/* Linux include/uapi/linux/netlink.h (musl ships no kernel headers). */
#define NETLINK_KOBJECT_UEVENT 15
struct sockaddr_nl
{
	unsigned short nl_family;
	unsigned short nl_pad;
	unsigned int nl_pid;
	unsigned int nl_groups;
};

#define VPORT_A		"vport0p1"
#define VPORT_B		"vport0p2"
#define VPORT_ALONE	"vport0p3"
/* Ports appear after boot, as the host names them. */
#define VPORT_WAIT_MS	5000
/* More than every queue on the way holds: the host makes the writer wait. */
#define VPORT_BULK	(4L * 1024 * 1024)

static unsigned char vport_out[32768];
static unsigned char vport_in[32768];

/* The poll events of @fd among @events, after at most @ms. */
static long vport_poll(long fd, short events, long ms)
{
	struct pollfd p = { .fd = (int)fd, .events = events };
	struct timespec ts = { ms / 1000, (ms % 1000) * 1000000 };
	long n = S5(SYS_ppoll, &p, 1, &ts, 0, 8);

	return n < 0 ? n : p.revents;
}

/* open(2) of /dev/@name, waiting for the port to appear. */
static long vport_open(const char *name, int flags)
{
	char path[64] = "/dev/";
	long end = rt_now_ms() + VPORT_WAIT_MS;
	long fd;

	rt_cat(path, sizeof(path), name);
	while ((fd = S3(SYS_openat, AT_FDCWD, path, flags)) == -ENOENT && rt_now_ms() < end)
		rt_sleep_ms(20);
	return fd;
}

/* @fd's host end is open: poll() stops saying POLLHUP. */
static int vport_connected(long fd)
{
	long end = rt_now_ms() + VPORT_WAIT_MS;

	while (vport_poll(fd, POLLOUT, 0) & POLLHUP)
	{
		if (rt_now_ms() >= end)
			return 0;
		rt_sleep_ms(20);
	}
	return 1;
}

static int vport_present(void)
{
	conf_mounts();
	return conf_virtio_has_device(VIRTIO_ID_CONSOLE);
}

/* Bytes both ways between two ports, blocking and not. */
int virtio_port_data(void)
{
	char buf[16];
	long a, b, pid, n;
	long sent = 0, got = 0, i;
	int status;

	if (!vport_present())
		return CONF_TCONF;
	OK(a, vport_open(VPORT_A, O_RDWR | O_NONBLOCK));
	OK(b, vport_open(VPORT_B, O_RDWR | O_NONBLOCK));
	CHECK(vport_connected(a));
	CHECK(vport_connected(b));
	EXPECT(vport_poll(a, POLLIN | POLLOUT, 0), POLLOUT);
	EXPECT_ERR(S3(SYS_read, b, buf, sizeof(buf)), EAGAIN);

	EXPECT(S3(SYS_write, a, "to host", 7), 7);
	EXPECT(vport_poll(b, POLLIN, 5000), POLLIN);
	/* A short read leaves the rest for the next one. */
	EXPECT(S3(SYS_read, b, buf, 3), 3);
	CHECK(rt_memeq(buf, "to ", 3));
	EXPECT(vport_poll(b, POLLIN, 0), POLLIN);
	EXPECT_ERR(S3(SYS_read, b, 8, 4), EFAULT);
	EXPECT(S3(SYS_read, b, buf, sizeof(buf)), 4);
	CHECK(rt_memeq(buf, "host", 4));
	EXPECT(S3(SYS_write, b, "and back", 8), 8);
	EXPECT(vport_poll(a, POLLIN, 5000), POLLIN);
	EXPECT(S3(SYS_read, a, buf, sizeof(buf)), 8);
	CHECK(rt_memeq(buf, "and back", 8));

	/* A reader that waits wakes for the data. */
	EXPECT(S3(SYS_fcntl, b, F_SETFL, O_RDWR), 0);
	OK(pid, rt_fork());
	if (pid == 0)
	{
		n = S3(SYS_read, b, buf, sizeof(buf));
		rt_exit(n == 4 && rt_memeq(buf, "wake", 4) ? 0 : 1);
	}
	rt_sleep_ms(50);
	EXPECT(S3(SYS_write, a, "wake", 4), 4);
	EXPECT(conf_child_status(pid, &status, 5000), pid);
	EXPECT(status, 0);

	/* A writer faster than its reader waits; nothing is lost or moved. */
	OK(pid, rt_fork());
	if (pid == 0)
	{
		if (S3(SYS_fcntl, a, F_SETFL, O_RDWR) != 0)
			rt_exit(2);
		while (sent < VPORT_BULK)
		{
			for (i = 0; i < (long)sizeof(vport_out); i++)
				vport_out[i] = (unsigned char)((sent + i) % 251);
			n = VPORT_BULK - sent;
			if (n > (long)sizeof(vport_out))
				n = (long)sizeof(vport_out);
			n = S3(SYS_write, a, vport_out, n);
			if (n <= 0)
				rt_exit(3);
			sent += n;
		}
		rt_exit(0);
	}
	rt_sleep_ms(100);
	while (got < VPORT_BULK)
	{
		CHECK(vport_poll(b, POLLIN, 10000) & POLLIN);
		OK(n, S3(SYS_read, b, vport_in, sizeof(vport_in)));
		CHECK(n > 0);
		for (i = 0; i < n && vport_in[i] == (unsigned char)((got + i) % 251); i++)
			;
		EXPECT(i, n);
		got += n;
	}
	EXPECT(got, VPORT_BULK);
	EXPECT(conf_child_status(pid, &status, 5000), pid);
	EXPECT(status, 0);
	EXPECT(S1(SYS_close, a), 0);
	EXPECT(S1(SYS_close, b), 0);
	return CONF_PASS;
}

/*
 * One open at a time, no file position, and a port whose host end is
 * closed: reads are end of file, poll() says POLLHUP and never POLLOUT,
 * and a write waits.
 */
int virtio_port_open(void)
{
	struct stat st;
	char byte;
	long fd;

	if (!vport_present())
		return CONF_TCONF;
	OK(fd, vport_open(VPORT_ALONE, O_RDWR | O_NONBLOCK));
	EXPECT(S2(SYS_fstat, fd, &st), 0);
	CHECK(S_ISCHR(st.st_mode));
	EXPECT(st.st_mode & 07777, 0600);
	EXPECT_ERR(S3(SYS_openat, AT_FDCWD, "/dev/" VPORT_ALONE, O_RDWR), EBUSY);
	EXPECT_ERR(S3(SYS_lseek, fd, 0, SEEK_SET), ESPIPE);
	EXPECT(vport_poll(fd, POLLIN | POLLOUT, 0), POLLIN | POLLHUP);
	EXPECT(S3(SYS_read, fd, &byte, 1), 0);
	EXPECT(S3(SYS_write, fd, &byte, 0), 0);
	EXPECT_ERR(S3(SYS_write, fd, "x", 1), EAGAIN);
	EXPECT(S1(SYS_close, fd), 0);
	/* Closed, it opens again. */
	OK(fd, S3(SYS_openat, AT_FDCWD, "/dev/" VPORT_ALONE, O_RDONLY));
	EXPECT(S3(SYS_read, fd, &byte, 1), 0);
	EXPECT(S1(SYS_close, fd), 0);
	return CONF_PASS;
}

/*
 * The first virtio disk's first partition and vport0p1 can share a
 * (major, minor): Linux numbers character and block devices apart.
 * open() of the port must still be the port. The runner puts that
 * partition on x86; where there is none, the port alone is checked.
 */
int virtio_port_rdev(void)
{
	struct stat port, part, opened;
	char buf[32];
	long fd;
	long named;

	if (!vport_present())
		return CONF_TCONF;
	OK(fd, vport_open(VPORT_A, O_RDWR | O_NONBLOCK));
	CHECK(vport_connected(fd));
	EXPECT(S2(SYS_fstat, fd, &opened), 0);
	CHECK(S_ISCHR(opened.st_mode));
	EXPECT(vport_poll(fd, POLLIN | POLLOUT, 0), POLLOUT);
	EXPECT_ERR(S3(SYS_read, fd, buf, sizeof(buf)), EAGAIN);
	named = S4(SYS_newfstatat, AT_FDCWD, "/dev/vda1", &part, 0);
	if (named == 0)
	{
		EXPECT(S4(SYS_newfstatat, AT_FDCWD, "/dev/" VPORT_A, &port, 0), 0);
		CHECK(S_ISBLK(part.st_mode));
		CHECK(S_ISCHR(port.st_mode));
		CHECK(part.st_rdev == port.st_rdev);
	}
	EXPECT(S1(SYS_close, fd), 0);
	return CONF_PASS;
}

/* The text of @path in @buf, NUL-terminated: its length or -errno. */
static long vport_slurp(const char *path, char *buf, size_t size)
{
	long fd = S3(SYS_openat, AT_FDCWD, path, O_RDONLY);
	long n;

	if (fd < 0)
		return fd;
	n = S3(SYS_read, fd, buf, size - 1);
	S1(SYS_close, fd);
	buf[n > 0 ? n : 0] = 0;
	return n;
}

/*
 * What udev makes /dev/virtio-ports/<name> from: the port's name and number
 * in /sys/class/virtio-ports, and an event of that subsystem.
 */
int virtio_port_sysfs(void)
{
	static const char dir[] = "/sys/class/virtio-ports/" VPORT_B;
	struct sockaddr_nl nl = { .nl_family = AF_NETLINK, .nl_groups = 1 };
	static char buf[4096];
	char path[96], dev[32];
	struct stat st;
	long fd, sock, n, i;
	long end = rt_now_ms() + VPORT_WAIT_MS;
	int subsystem = 0, devname = 0;

	if (!vport_present())
		return CONF_TCONF;
	path[0] = 0;
	rt_cat(path, sizeof(path), dir);
	rt_cat(path, sizeof(path), "/name");
	while ((n = vport_slurp(path, buf, sizeof(buf))) == -ENOENT && rt_now_ms() < end)
		rt_sleep_ms(20);
	EXPECT(n, 15);
	CHECK(rt_streq(buf, "org.ir0.conf.2\n"));

	EXPECT(S4(SYS_newfstatat, AT_FDCWD, "/dev/" VPORT_B, &st, 0), 0);
	dev[0] = 0;
	rt_catn(dev, sizeof(dev), (long)major(st.st_rdev));
	rt_cat(dev, sizeof(dev), ":");
	rt_catn(dev, sizeof(dev), (long)minor(st.st_rdev));
	rt_cat(dev, sizeof(dev), "\n");
	path[0] = 0;
	rt_cat(path, sizeof(path), dir);
	rt_cat(path, sizeof(path), "/dev");
	CHECK(vport_slurp(path, buf, sizeof(buf)) > 0);
	CHECK(rt_streq(buf, dev));

	/* The event udevadm trigger asks for, as the kernel sends its own. */
	OK(sock, S3(SYS_socket, AF_NETLINK, SOCK_RAW | SOCK_NONBLOCK, NETLINK_KOBJECT_UEVENT));
	EXPECT(S3(SYS_bind, sock, &nl, sizeof(nl)), 0);
	path[0] = 0;
	rt_cat(path, sizeof(path), dir);
	rt_cat(path, sizeof(path), "/uevent");
	OK(fd, S3(SYS_openat, AT_FDCWD, path, O_WRONLY));
	EXPECT(S3(SYS_write, fd, "change", 6), 6);
	EXPECT(S1(SYS_close, fd), 0);
	EXPECT(vport_poll(sock, POLLIN, 2000), POLLIN);
	OK(n, S3(SYS_read, sock, buf, sizeof(buf) - 1));
	buf[n] = 0;
	CHECK(rt_memeq(buf, "change@/devices/", 16));
	for (i = 0; i < n; i += (long)rt_strlen(buf + i) + 1)
	{
		subsystem |= rt_streq(buf + i, "SUBSYSTEM=virtio-ports");
		devname |= rt_streq(buf + i, "DEVNAME=" VPORT_B);
	}
	CHECK(subsystem);
	CHECK(devname);
	EXPECT(S1(SYS_close, sock), 0);
	return CONF_PASS;
}
