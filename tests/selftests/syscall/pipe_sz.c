/**
 * IR0 Kernel — Core system software
 * Copyright (C) 2026  Iván Rodriguez
 *
 * File: pipe_sz.c
 * Description: F_GETPIPE_SZ returns the pipe capacity, 64 KiB for a new
 *              pipe (Linux PIPE_DEF_BUFFERS pages). F_SETPIPE_SZ of that
 *              size succeeds, and a larger one resizes the pipe for both
 *              ends.
 */

/* SPDX-License-Identifier: GPL-3.0-only */


#include "ir0/ksft.h"

#include <errno.h>
#include <fcntl.h>
#include <unistd.h>

/* Linux fcntl.h; older libc headers lack them. */
#ifndef F_SETPIPE_SZ
#define F_SETPIPE_SZ 1031
#endif
#ifndef F_GETPIPE_SZ
#define F_GETPIPE_SZ 1032
#endif

static int open_pipe(int fds[2])
{
	return pipe(fds);
}

/* fcntl(2): -1 and errno on failure. */
static long fcntl_cmd(int fd, int cmd, long arg)
{
	return fcntl(fd, cmd, arg);
}

int main(void)
{
	int fds[2];
	int pass;
	long got;
	long same;
	long bigger;

	ksft_set_plan(1);
	pass = 0;

	if (open_pipe(fds) < 0)
		goto out;
	got = fcntl_cmd(fds[0], F_GETPIPE_SZ, 0);
	if (got != 65536)
		goto out;
	same = fcntl_cmd(fds[0], F_SETPIPE_SZ, 65536);
	if (same != 65536)
		goto out;
	bigger = fcntl_cmd(fds[0], F_SETPIPE_SZ, 131072);
	if (bigger != 131072 || fcntl_cmd(fds[1], F_GETPIPE_SZ, 0) != 131072)
		goto out;
	pass = 1;
out:
	ksft_test_result(pass, "pipe_sz");
	return ksft_exit();
}
