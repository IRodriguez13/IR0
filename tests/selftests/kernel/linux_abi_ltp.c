/**
 * IR0 Kernel — Core system software
 * Copyright (C) 2026  Iván Rodriguez
 *
 * File: linux_abi_ltp.c
 * Description: Selftest: Linux ABI divergences found by the LTP syscalls
 *              set (Documentation/ai_driven_dev/ltp-baseline.md). One case
 *              per fixed bug; each passes on Linux and on IR0. Run by
 *              make ir0-selftest-ltp-abi-{x86,arm64}.
 */

/* SPDX-License-Identifier: GPL-3.0-only */

#include "conf.h"

#include <sys/stat.h>
#include <sys/time.h>
#include <sys/wait.h>

#ifndef SYS_fchmodat2
#define SYS_fchmodat2 452
#endif
#ifndef SYS_faccessat2
#define SYS_faccessat2 439
#endif

#define WAIT_MS 5000L
/* A register value no caller of a three-argument syscall clears. */
#define STALE_ARG 0x5a5a5a5aL

static long mode_of(const char *path)
{
	struct stat st;

	if (S4(SYS_newfstatat, AT_FDCWD, path, &st, 0) != 0)
		return -1;
	return (long)(st.st_mode & 07777);
}

/*
 * fchmodat(2) takes three arguments (fs/open.c); musl's chmod() on arm64
 * issues it with whatever the fourth register holds. Flags belong to
 * fchmodat2(2).
 */
int ltp_fchmodat_ignores_fourth_arg(void)
{
	long fd = conf_creat("f", 0);

	CHECK(fd >= 0);
	EXPECT(S4(SYS_fchmodat, AT_FDCWD, "f", 0640, STALE_ARG), 0);
	EXPECT(mode_of("f"), 0640);
	EXPECT(S4(SYS_fchmodat2, AT_FDCWD, "f", 0600, 0), 0);
	EXPECT(mode_of("f"), 0600);
	EXPECT_ERR(S4(SYS_fchmodat2, AT_FDCWD, "f", 0600, STALE_ARG), EINVAL);
	return CONF_PASS;
}

/* faccessat(2) has three arguments too; AT_EACCESS needs faccessat2(2). */
int ltp_faccessat_ignores_fourth_arg(void)
{
	long fd = conf_creat("f", 0);

	CHECK(fd >= 0);
	EXPECT(S4(SYS_faccessat, AT_FDCWD, "f", R_OK | W_OK, STALE_ARG), 0);
	EXPECT(S4(SYS_faccessat2, AT_FDCWD, "f", R_OK, AT_EACCESS), 0);
	EXPECT_ERR(S4(SYS_faccessat2, AT_FDCWD, "f", R_OK, STALE_ARG), EINVAL);
	return CONF_PASS;
}

/*
 * open(O_DIRECTORY) of a FIFO is ENOTDIR from the lookup (fs/namei.c
 * do_open()), before the FIFO open waits for a writer. LTP's tst_rmdir()
 * probes every entry that way.
 */
int ltp_open_directory_fifo_enotdir(void)
{
	long pid;
	int status = 0;

	EXPECT(S4(SYS_mknodat, AT_FDCWD, "p", S_IFIFO | 0600, 0), 0);
	OK(pid, rt_fork());
	if (pid == 0)
	{
		long r = S4(SYS_openat, AT_FDCWD, "p",
			    O_RDONLY | O_DIRECTORY | O_NOFOLLOW, 0);

		rt_exit(r == -ENOTDIR ? 0 : 1);
	}
	EXPECT(conf_child_status(pid, &status, WAIT_MS), pid);
	CHECK(RT_EXITED(status) && RT_EXITCODE(status) == 0);
	return CONF_PASS;
}

