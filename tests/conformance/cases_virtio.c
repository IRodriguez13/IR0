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
#include <sys/stat.h>
#include <sys/sysmacros.h>
#include <sys/wait.h>
#include <time.h>

#define VIRTIO_ID_CONSOLE "0x0003"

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
