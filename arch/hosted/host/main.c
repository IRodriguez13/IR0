/* SPDX-License-Identifier: GPL-3.0-only */
/**
 * IR0 Kernel - Hosted: the program
 *
 * Copyright (C) 2026 Iván Rodriguez
 *
 * File: main.c
 * Description: main() of IR0 as a process of the host: its arguments are the
 *              command line of the kernel, but for mem=, the size of RAM,
 *              each disk=, a file that is a disk, and ktm=, a socket.
 */

#define _GNU_SOURCE

#include "../host.h"
#include "internal.h"

#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/prctl.h>
#include <sys/random.h>
#include <unistd.h>

#define RAM_DEFAULT (256UL << 20)
#define RAM_MIN (64UL << 20)
#define RAM_ALIGN (2UL << 20)

static char cmdline[1024];

/*
 * What the host's ps and top show for this process: the kernel and its ISA.
 * The command line (ps -ef, htop) has room for all of it; the task name
 * (plain ps, top) has 15 characters.
 */
static const char proc_title[] = "IR0 kernel (" HOSTED_ISA ")";
static const char proc_comm[] = "IR0 kernel";

static size_t parse_size(const char *text)
{
	char *end;
	unsigned long long n = strtoull(text, &end, 0);

	switch (*end)
	{
	case 'G':
	case 'g':
		n <<= 30;
		end++;
		break;
	case 'M':
	case 'm':
		n <<= 20;
		end++;
		break;
	default:
		break;
	}
	n &= ~(unsigned long long)(RAM_ALIGN - 1);
	return *end == '\0' && n >= RAM_MIN ? (size_t)n : 0;
}

int host_random(void *buf, size_t len)
{
	return getrandom(buf, len, 0) == (ssize_t)len ? 0 : -EIO;
}

void host_exit(int status)
{
	host_console_restore();
	host_link_close();
	_exit(status);
}

int main(int argc, char **argv)
{
	size_t ram = RAM_DEFAULT;
	size_t len = 0;
	int i;

	/*
	 * argv[0] is the first word of /proc/self/cmdline: run this program
	 * again under that name. If the exec fails, the old name stays.
	 */
	if (strcmp(argv[0], proc_title) != 0)
	{
		argv[0] = (char *)proc_title;
		execv("/proc/self/exe", argv);
	}
	(void)prctl(PR_SET_NAME, proc_comm, 0, 0, 0);

	for (i = 1; i < argc; i++)
	{
		size_t n = strlen(argv[i]);

		if (strncmp(argv[i], "mem=", 4) == 0)
		{
			ram = parse_size(argv[i] + 4);
			if (ram == 0)
			{
				fprintf(stderr, "%s: at least mem=64M\n",
					argv[0]);
				return 2;
			}
			continue;
		}
		if (strncmp(argv[i], "smp=", 4) == 0)
		{
			if (host_cpu_set_count((unsigned int)atoi(argv[i] + 4)) != 0)
			{
				fprintf(stderr, "%s: smp= takes 1 to 64 CPUs\n",
					argv[0]);
				return 2;
			}
			continue;
		}
		if (strncmp(argv[i], "disk=", 5) == 0)
		{
			int err = host_disk_add(argv[i] + 5);

			if (err != 0)
			{
				fprintf(stderr, "%s: %s: %s\n", argv[0],
					argv[i] + 5, strerror(-err));
				return 2;
			}
			continue;
		}
		if (strncmp(argv[i], "ktm=", 4) == 0)
		{
			int err = host_link_listen(argv[i] + 4);

			if (err != 0)
			{
				fprintf(stderr, "%s: %s: %s\n", argv[0],
					argv[i] + 4, strerror(-err));
				return 2;
			}
			continue;
		}
		if (len + n + 2 > sizeof(cmdline))
		{
			fprintf(stderr, "%s: command line too long\n", argv[0]);
			return 2;
		}
		if (len)
			cmdline[len++] = ' ';
		memcpy(cmdline + len, argv[i], n);
		len += n;
	}
	host_signals_init();
	host_console_init();
	hosted_start(cmdline, ram);
}
