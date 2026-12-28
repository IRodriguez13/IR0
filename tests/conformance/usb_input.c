// SPDX-License-Identifier: GPL-3.0-only
/*
 * IR0 Kernel — Core system software
 * Copyright (C) 2026 Iván Rodriguez
 *
 * File: usb_input.c
 * Description: /sbin/init of the USB HID smoke (tests/smoke/smoke_usb_hid.py):
 *              names every event node on the USB bus, then prints each event
 *              it reads from them until the F12 key goes up. The script on the
 *              host presses the keys and judges what was printed.
 */

#include "rt.h"

#include <poll.h>
#include <sys/ioctl.h>
#include <termios.h>

#define NODES 10
#define BUS_USB_ 3
#define EV_KEY_ 1
#define KEY_F12_ 88
#define EVIOCGID_ 0x80084502UL
#define EVIOCGNAME_80 0x80504506UL
#define QUIET_MS 60000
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

/* "USBIN <what> <v[0]> ... <text>", in one write. */
static void say(const char *what, const long *v, int count, const char *text)
{
	char line[160];
	int i;

	line[0] = 0;
	rt_cat(line, sizeof(line), "USBIN ");
	rt_cat(line, sizeof(line), what);
	for (i = 0; i < count; i++)
	{
		rt_cat(line, sizeof(line), " ");
		rt_catn(line, sizeof(line), v[i]);
	}
	rt_cat(line, sizeof(line), text);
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

/*
 * A task gets to run on every CPU, this one: an idle CPU looks for PS/2 bytes,
 * and the machine has no controller to say that there are none.
 */
static void visit_cpus(void)
{
	unsigned long all = 0;
	long cpu;

	(void)S3(SYS_sched_getaffinity, 0, sizeof(all), &all);
	for (cpu = 0; cpu < (long)(8 * sizeof(all)); cpu++)
	{
		unsigned long one = 1UL << cpu;

		if (!(all & one))
			continue;
		(void)S3(SYS_sched_setaffinity, 0, sizeof(one), &one);
		rt_sleep_ms(20);
		say("cpu", &cpu, 1, "");
	}
	(void)S3(SYS_sched_setaffinity, 0, sizeof(all), &all);
}

/* The rows of /proc/interrupts with an xHCI controller. */
static void say_interrupts(void)
{
	static char text[8192];
	static const char want[] = "xhci_hcd";
	long fd = S4(SYS_openat, AT_FDCWD, "/proc/interrupts", O_RDONLY, 0);
	size_t start = 0;
	size_t i;
	long got;

	if (fd < 0)
		return;
	got = S3(SYS_read, fd, text, sizeof(text) - 1);
	S1(SYS_close, fd);
	for (i = 0; got > 0 && i < (size_t)got; i++)
	{
		if (rt_memeq(text + i, want, sizeof(want) - 1))
		{
			long line;

			while (text[start] == ' ')
				start++;
			line = rt_atol(text + start);
			say("irq", &line, 1, "");
		}
		if (text[i] == '\n')
			start = i + 1;
	}
}

/* Open the USB event nodes and name them; returns how many there are. */
static int open_nodes(void)
{
	char path[] = "/dev/input/event0";
	char name[81];
	unsigned short id[4];
	int count = 0;
	int i;

	for (i = 0; i < NODES; i++)
	{
		long node = i;
		long fd;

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
		rt_fill(name, 0, sizeof(name));
		(void)S3(SYS_ioctl, fd, EVIOCGNAME_80, name + 1);
		name[0] = ' ';
		name[sizeof(name) - 1] = 0;
		say("dev", &node, 1, name);
		nodes[count].fd = (int)fd;
		nodes[count].events = POLLIN;
		node_id[count++] = i;
	}
	return count;
}

/* Print what node @n has queued; 1 once F12 went up. */
static int print_events(int n)
{
	struct event ev[16];
	long got = S3(SYS_read, nodes[n].fd, ev, sizeof(ev));
	int stop = 0;
	long i;

	if (got < 0)
	{
		say("read-error", &got, 1, "");
		return got != -EAGAIN;
	}
	for (i = 0; i < got / (long)sizeof(ev[0]); i++)
	{
		long v[] = { node_id[n], ev[i].type, ev[i].code, ev[i].value };

		say("ev", v, 4, "");
		if (ev[i].type == EV_KEY_ && ev[i].code == KEY_F12_ &&
		    ev[i].value == 0)
			stop = 1;
	}
	return stop;
}

int rt_main(int argc, char **argv)
{
	struct timespec quiet = { QUIET_MS / 1000, 0 };
	int stop = 0;
	long count;
	int i;

	echo_off();
	rt_sleep_ms(BOOT_LOG_MS);
	(void)S5(SYS_mount, "devtmpfs", "/dev", "devtmpfs", 0, 0);
	(void)S5(SYS_mount, "proc", "/proc", "proc", 0, 0);
	visit_cpus();
	say_interrupts();
	count = open_nodes();
	say("ready", &count, 1, "");
	while (count > 0 && !stop)
	{
		if (S5(SYS_ppoll, nodes, count, &quiet, 0, 0) <= 0)
		{
			say("quiet", 0, 0, "");
			break;
		}
		for (i = 0; i < count; i++)
			if (nodes[i].revents)
				stop |= print_events(i);
	}
	say("done", 0, 0, "");
	for (;;)
		rt_sleep_ms(1000);
}
