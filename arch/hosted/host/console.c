/* SPDX-License-Identifier: GPL-3.0-only */
/**
 * IR0 Kernel - Hosted: the terminal
 *
 * Copyright (C) 2026 Iván Rodriguez
 *
 * File: console.c
 * Description: The console of the machine is standard input and output, and
 *              a backtrace goes there too.
 */

#define _GNU_SOURCE

#include "../host.h"
#include "internal.h"

#include <errno.h>
#include <poll.h>
#include <stdio.h>
#include <string.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <termios.h>
#include <unistd.h>

#define BACKTRACE_MAX 32

static struct termios saved_termios;
static int termios_saved;

void host_console_init(void)
{
	struct termios raw;

	if (!isatty(STDIN_FILENO) || tcgetattr(STDIN_FILENO, &raw) != 0)
		return;
	saved_termios = raw;
	termios_saved = 1;
	/* The tty of the kernel edits and echoes; ^C still ends the program. */
	raw.c_lflag &= ~(tcflag_t)(ICANON | ECHO);
	tcsetattr(STDIN_FILENO, TCSANOW, &raw);
}

void host_console_restore(void)
{
	if (termios_saved)
		tcsetattr(STDIN_FILENO, TCSANOW, &saved_termios);
}

void host_console_write(const char *buf, size_t len)
{
	while (len > 0)
	{
		ssize_t n = write(STDOUT_FILENO, buf, len);

		if (n < 0 && errno == EINTR)
			continue;
		if (n <= 0)
			return;
		buf += n;
		len -= (size_t)n;
	}
}

int host_console_read(void)
{
	struct pollfd pfd = { .fd = STDIN_FILENO, .events = POLLIN };
	unsigned char c;

	if (poll(&pfd, 1, 0) != 1 || read(STDIN_FILENO, &c, 1) != 1)
		return -1;
	return c;
}

/* A frame starts with the caller's frame and the return address. */
static int read_frame(uintptr_t fp, uintptr_t out[2])
{
	int fds[2];
	int ok = 0;

	if (fp == 0 || (fp & (sizeof(uintptr_t) - 1)) != 0 || pipe(fds) != 0)
		return 0;
	/* The kernel of the host checks the address: a bad one is EFAULT. */
	if (write(fds[1], (void *)fp, 2 * sizeof(uintptr_t)) ==
	    (ssize_t)(2 * sizeof(uintptr_t)))
		ok = read(fds[0], out, 2 * sizeof(uintptr_t)) ==
		     (ssize_t)(2 * sizeof(uintptr_t));
	close(fds[0]);
	close(fds[1]);
	return ok;
}

/* Names and lines come from addr2line, when the host has it. */
static int print_named(char *const addrs[], unsigned int n)
{
	char *args[BACKTRACE_MAX + 8];
	char exe[64];
	unsigned int i = 0;
	unsigned int a;
	int status;
	pid_t pid;

	snprintf(exe, sizeof(exe), "/proc/%d/exe", (int)getpid());
	args[i++] = "addr2line";
	args[i++] = "-apfs";
	args[i++] = "-e";
	args[i++] = exe;
	for (a = 0; a < n; a++)
		args[i++] = addrs[a];
	args[i] = NULL;
	pid = fork();
	if (pid < 0)
		return -1;
	if (pid == 0)
	{
		execvp(args[0], args);
		_exit(127);
	}
	while (waitpid(pid, &status, 0) < 0)
	{
		if (errno != EINTR)
			return -1;
	}
	return WIFEXITED(status) && WEXITSTATUS(status) == 0 ? 0 : -1;
}

void host_backtrace(uintptr_t ip, uintptr_t fp)
{
	static char text[BACKTRACE_MAX][20];
	char *addrs[BACKTRACE_MAX];
	uintptr_t frame[2];
	unsigned int n = 0;
	unsigned int i;

	for (;;)
	{
		snprintf(text[n], sizeof(text[n]), "0x%lx", (unsigned long)ip);
		addrs[n] = text[n];
		n++;
		if (n == BACKTRACE_MAX || !read_frame(fp, frame) ||
		    frame[1] == 0)
			break;
		/* A return address is after the call: name the call. */
		ip = frame[1] - 1;
		/* Callers are higher up the stack: anything else is a loop. */
		if (frame[0] != 0 && frame[0] <= fp)
			break;
		fp = frame[0];
	}
	if (print_named(addrs, n) == 0)
		return;
	for (i = 0; i < n; i++)
	{
		host_console_write(addrs[i], strlen(addrs[i]));
		host_console_write("\n", 1);
	}
}
