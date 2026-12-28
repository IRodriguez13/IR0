// SPDX-License-Identifier: GPL-3.0-only
/*
 * IR0 Kernel — Core system software
 * Copyright (C) 2026 Iván Rodriguez
 *
 * File: usb_hotplug.c
 * Description: /sbin/init of the USB hotplug smoke
 *              (tests/smoke/smoke_usb_hid.py --hotplug): counts the USB devices
 *              in /sys, reads what lsusb reads of each, and prints the
 *              events of the USB event nodes. The script on the host plugs
 *              and unplugs devices and judges it.
 */

#include "rt.h"

#include <dirent.h>
#include <poll.h>
#include <sys/ioctl.h>
#include <termios.h>

#define NODES 10
#define BUS_USB_ 3
#define EV_KEY_ 1
#define EVIOCGID_ 0x80084502UL
/* Every so often: each node is opened when it appears. */
#define ROUND_MS 50
#define ROUNDS 3600
/* The kernel still logs what init's exec did: its lines would cut ours. */
#define BOOT_LOG_MS 1000

struct event
{
	long sec, usec;
	unsigned short type, code;
	int value;
};

static struct pollfd nodes[NODES];
static int node_id[NODES];
static int nodes_count;
/* Devices, rounds, events, and keyboard ones pressed. */
static long devices = -1;
static long rounds, events, keys;

/* "USBHP <what> <v[0]> ...", in one write. */
static void say(const char *what, const long *v, int count)
{
	char line[160];
	int i;

	line[0] = 0;
	rt_cat(line, sizeof(line), "USBHP ");
	rt_cat(line, sizeof(line), what);
	for (i = 0; i < count; i++)
	{
		rt_cat(line, sizeof(line), " ");
		rt_catn(line, sizeof(line), v[i]);
	}
	rt_cat(line, sizeof(line), "\n");
	S3(SYS_write, 1, line, rt_strlen(line));
}

/* The console is a terminal: what the keys echo would cut our lines too. */
static void echo_off(void)
{
	struct termios t;

	if (S3(SYS_ioctl, 0, TCGETS, &t) != 0)
		return;
	t.c_lflag &= ~(tcflag_t)ECHO;
	(void)S3(SYS_ioctl, 0, TCSETS, &t);
}

static int is_digits(const char *s)
{
	if (!*s)
		return 0;
	for (; *s; s++)
	{
		if (*s < '0' || *s > '9')
			return 0;
	}
	return 1;
}

/* A device in /sys, not a root hub and not an interface. */
static int is_device(const char *name)
{
	const char *s;

	if (rt_memeq(name, "usb", 3) || name[0] == '.')
		return 0;
	for (s = name; *s; s++)
	{
		if (*s == ':')
			return 0;
	}
	return 1;
}

/* Read up to @len bytes of @path; the length, or -1. */
static long read_file(const char *path, void *buf, long len)
{
	long fd = S4(SYS_openat, AT_FDCWD, path, O_RDONLY, 0);
	long got;

	if (fd < 0)
		return -1;
	got = S3(SYS_read, fd, buf, len);
	S1(SYS_close, fd);
	return got;
}

/*
 * What lsusb reads of the device @name: busnum, devnum and the cached
 * descriptors. 1: they agree with each other.
 */
static int describe(const char *name, int tell)
{
	char path[80];
	char text[16];
	unsigned char desc[18];
	long bus, dev, got;

	path[0] = 0;
	rt_cat(path, sizeof(path), "/sys/bus/usb/devices/");
	rt_cat(path, sizeof(path), name);
	rt_cat(path, sizeof(path), "/busnum");
	got = read_file(path, text, sizeof(text) - 1);
	if (got <= 0)
		return got < 0 ? -1 : 0;
	text[got] = 0;
	bus = rt_atol(text);
	path[0] = 0;
	rt_cat(path, sizeof(path), "/sys/bus/usb/devices/");
	rt_cat(path, sizeof(path), name);
	rt_cat(path, sizeof(path), "/devnum");
	got = read_file(path, text, sizeof(text) - 1);
	if (got <= 0)
		return got < 0 ? -1 : 0;
	text[got] = 0;
	dev = rt_atol(text);
	path[0] = 0;
	rt_cat(path, sizeof(path), "/sys/bus/usb/devices/");
	rt_cat(path, sizeof(path), name);
	rt_cat(path, sizeof(path), "/descriptors");
	got = read_file(path, desc, sizeof(desc));
	if (got < 0)
		return -1;
	if (got < (long)sizeof(desc) || desc[0] != 18 || desc[1] != 1)
		return 0;
	if (bus < 1 || dev < 2)
		return 0;
	if (tell)
		say("desc", (long[]){ bus, dev, desc[8] | (desc[9] << 8) }, 3);
	return 1;
}

/* How many USB devices, hubs and interfaces not counted; @tell: say each. */
static long count_devices(int tell)
{
	long fd = S4(SYS_openat, AT_FDCWD, "/sys/bus/usb/devices",
		     O_RDONLY | O_DIRECTORY, 0);
	static char buf[4096];
	long count = 0;
	long got;

	if (fd < 0)
		return fd == -ENOENT ? 0 : -1;
	while ((got = S3(SYS_getdents64, fd, buf, sizeof(buf))) > 0)
	{
		for (long at = 0; at < got;)
		{
			struct dirent *d = (struct dirent *)(buf + at);
			int seen;

			at += d->d_reclen;
			if (!is_device(d->d_name))
				continue;
			/* Gone between the listing and the read: not a fault. */
			seen = describe(d->d_name, tell);
			if (seen < 0)
				continue;
			if (!seen)
			{
				S1(SYS_close, fd);
				return -1;
			}
			count++;
		}
	}
	S1(SYS_close, fd);
	return count;
}

/* Read the descriptors of /dev/bus/usb/BBB/DDD; 1: they are a device's. */
static int read_node(long bus, long dev)
{
	char path[] = "/dev/bus/usb/000/000";
	unsigned char desc[18];
	long fd;
	long got;

	if (bus < 1 || bus > 99 || dev < 1 || dev > 127)
		return 0;
	path[13] = (char)('0' + bus / 100);
	path[14] = (char)('0' + bus / 10 % 10);
	path[15] = (char)('0' + bus % 10);
	path[17] = (char)('0' + dev / 100);
	path[18] = (char)('0' + dev / 10 % 10);
	path[19] = (char)('0' + dev % 10);
	fd = S4(SYS_openat, AT_FDCWD, path, O_RDONLY, 0);
	if (fd < 0)
		return fd == -ENOENT;
	got = S3(SYS_read, fd, desc, sizeof(desc));
	S1(SYS_close, fd);
	return got == (long)sizeof(desc) && desc[0] == 18 && desc[1] == 1;
}

/* The nodes of bus @bus, which is @name: how many read as a device. */
static long list_bus(const char *name, long bus)
{
	char path[32] = "/dev/bus/usb/";
	long fd;
	static char buf[4096];
	long count = 0;
	long got;

	rt_cat(path, sizeof(path), name);
	fd = S4(SYS_openat, AT_FDCWD, path, O_RDONLY | O_DIRECTORY, 0);
	if (fd < 0)
		return fd == -ENOENT ? 0 : -1;
	while ((got = S3(SYS_getdents64, fd, buf, sizeof(buf))) > 0)
	{
		for (long at = 0; at < got;)
		{
			struct dirent *d = (struct dirent *)(buf + at);

			at += d->d_reclen;
			if (!is_digits(d->d_name))
				continue;
			if (!read_node(bus, rt_atol(d->d_name)))
			{
				S1(SYS_close, fd);
				return -1;
			}
			count++;
		}
	}
	S1(SYS_close, fd);
	return count;
}

/* The nodes in /dev/bus/usb: how many there are, or -1. */
static long list_nodes(void)
{
	long fd = S4(SYS_openat, AT_FDCWD, "/dev/bus/usb",
		     O_RDONLY | O_DIRECTORY, 0);
	static char buf[4096];
	long count = 0;
	long got;

	if (fd < 0)
		return fd == -ENOENT ? 0 : -1;
	while ((got = S3(SYS_getdents64, fd, buf, sizeof(buf))) > 0)
	{
		for (long at = 0; at < got;)
		{
			struct dirent *d = (struct dirent *)(buf + at);
			long sub;

			at += d->d_reclen;
			if (!is_digits(d->d_name))
				continue;
			sub = list_bus(d->d_name, rt_atol(d->d_name));
			if (sub < 0)
			{
				S1(SYS_close, fd);
				return -1;
			}
			count += sub;
		}
	}
	S1(SYS_close, fd);
	return count;
}

/* 1: event node @i is already open. */
static int already(int i)
{
	int n;

	for (n = 0; n < nodes_count; n++)
	{
		if (node_id[n] == i)
			return 1;
	}
	return 0;
}

/* Open the USB event nodes that are not open yet. */
static void open_nodes(void)
{
	char path[] = "/dev/input/event0";
	unsigned short id[4];

	for (int i = 0; i < NODES && nodes_count < NODES; i++)
	{
		long fd;

		if (already(i))
			continue;
		path[sizeof(path) - 2] = (char)('0' + i);
		fd = S4(SYS_openat, AT_FDCWD, path, O_RDONLY | O_NONBLOCK, 0);
		if (fd < 0)
			continue;
		rt_fill(id, 0, sizeof(id));
		if (S3(SYS_ioctl, fd, EVIOCGID_, id) != 0 || id[0] != BUS_USB_)
		{
			S1(SYS_close, fd);
			continue;
		}
		nodes[nodes_count].fd = (int)fd;
		nodes[nodes_count].events = POLLIN;
		nodes[nodes_count].revents = 0;
		node_id[nodes_count] = i;
		nodes_count++;
		say("dev", (long[]){ i }, 1);
	}
}

/* A node that says it is gone: close it, so that its number may come back. */
static void drop_node(int n)
{
	S1(SYS_close, nodes[n].fd);
	say("gone", (long[]){ node_id[n] }, 1);
	nodes_count--;
	nodes[n] = nodes[nodes_count];
	node_id[n] = node_id[nodes_count];
}

/* Print what node @n has queued. */
static void print_events(int n)
{
	struct event ev[16];
	long got = S3(SYS_read, nodes[n].fd, ev, sizeof(ev));

	if (got < 0)
	{
		if (got == -ENODEV)
			drop_node(n);
		else if (got != -EAGAIN)
			say("read-error", (long[]){ got }, 1);
		return;
	}
	for (long i = 0; i < got / (long)sizeof(ev[0]); i++)
	{
		long v[] = { node_id[n], ev[i].type, ev[i].code, ev[i].value };

		say("ev", v, 4);
		events++;
		keys += ev[i].type == EV_KEY_ && ev[i].value == 1;
	}
}

int rt_main(int argc, char **argv)
{
	struct timespec round = { 0, ROUND_MS * 1000000L };

	(void)argc;
	(void)argv;
	rt_sleep_ms(BOOT_LOG_MS);
	echo_off();
	(void)S5(SYS_mount, "devtmpfs", "/dev", "devtmpfs", 0, 0);
	(void)S5(SYS_mount, "proc", "/proc", "proc", 0, 0);
	(void)S5(SYS_mount, "sysfs", "/sys", "sysfs", 0, 0);
	say("ready", 0, 0);
	for (rounds = 0; rounds < ROUNDS; rounds++)
	{
		long now = count_devices(0);

		if (list_nodes() < 0 || now < 0)
		{
			say("bad-node", 0, 0);
			break;
		}
		if (now != devices)
		{
			devices = now;
			/* A plug in between only changes the count again. */
			if (count_devices(1) < 0)
			{
				say("bad-node", 0, 0);
				break;
			}
			say("devices", &devices, 1);
		}
		else if (rounds % 20 == 0)
		{
			/* A kernel line can cut ours: say the count again. */
			say("devices", &devices, 1);
		}
		open_nodes();
		if (nodes_count > 0)
		{
			int ready = S5(SYS_ppoll, nodes, nodes_count, &round, 0, 0);

			for (int i = nodes_count - 1; ready > 0 && i >= 0; i--)
			{
				if (nodes[i].revents)
					print_events(i);
			}
		}
		else
		{
			rt_sleep_ms(ROUND_MS);
		}
	}
	say("done", (long[]){ devices, rounds, events, keys }, 4);
	for (;;)
		rt_sleep_ms(1000);
}
