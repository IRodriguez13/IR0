/**
 * IR0 Kernel — Core system software
 * Copyright (C) 2026  Iván Rodriguez
 *
 * File: namei_search.c
 * Description: A directory without execute permission hides every name
 *              inside it. stat returns EACCES whether or not that name
 *              exists, so the walk does not leak ENOENT.
 */

/* SPDX-License-Identifier: GPL-3.0-only */

#include <errno.h>
#include <fcntl.h>
#include <sys/syscall.h>
#include <unistd.h>

#include "ir0/ksft.h"

#ifndef SYS_newfstatat
#if defined(__x86_64__)
#define SYS_newfstatat 262
#else
#define SYS_newfstatat 79
#endif
#endif



static int stat_at(const char *path)
{
	unsigned char st[256];
	long ret;

	errno = 0;
	ret = syscall(SYS_newfstatat, AT_FDCWD, (long)path, (long)st, 0);
	if (ret == 0)
	{
		return 0;
	}
	return errno;
}

static int setup_tree(void)
{
	long vis;
	long ok;

	if (syscall(SYS_mkdirat, AT_FDCWD, (long)"/namei_ns", 0755) != 0)
	{
		return 0;
	}
	vis = syscall(SYS_openat, AT_FDCWD, (long)"/namei_ns/visible",
		      O_CREAT | O_WRONLY, 0644);
	if (vis < 0)
	{
		return 0;
	}
	if (close((int)vis) != 0)
	{
		return 0;
	}
	ok = syscall(SYS_openat, AT_FDCWD, (long)"/namei_ok",
		     O_CREAT | O_WRONLY, 0644);
	if (ok < 0)
	{
		return 0;
	}
	if (close((int)ok) != 0)
	{
		return 0;
	}
	/* Readable, so the name is visible, but not searchable. */
	if (syscall(SYS_fchmodat, AT_FDCWD, (long)"/namei_ns", 0644, 0) != 0)
	{
		return 0;
	}
	if (syscall(SYS_setuid, 1000) != 0)
	{
		return 0;
	}
	return 1;
}

int main(void)
{
	int pass;

	ksft_set_plan(1);
	if (!setup_tree())
	{
		ksft_test_result(0, "namei_search");
		return ksft_exit();
	}
	pass = stat_at("/namei_ns/visible") == EACCES &&
	       stat_at("/namei_ns/missing") == EACCES &&
	       stat_at("/namei_ok") == 0 &&
	       stat_at("/namei_missing") == ENOENT;
	ksft_test_result(pass, "namei_search");
	return ksft_exit();
}
