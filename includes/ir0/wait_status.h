/**
 * IR0 Kernel — Core system software
 * Copyright (C) 2026  Iván Rodriguez
 *
 * This file is part of the IR0 Operating System.
 * Distributed under the terms of the GNU General Public License v3.0.
 * See the LICENSE file in the project root for full license information.
 *
 * File: wait_status.h
 * Description: POSIX wait status encoding (Linux-compatible)
 */

/* SPDX-License-Identifier: GPL-3.0-only */

#pragma once

#include <stdint.h>
#include <linux/wait.h>

/* wait4(2) option bits Linux accepts (kernel/exit.c kernel_wait4()). */
#define WAIT4_VALID_OPTIONS \
	(WNOHANG | WUNTRACED | WCONTINUED | __WNOTHREAD | __WALL | __WCLONE)

/* waitid(2) option bits (Linux kernel_waitid()); WSTOPPED is WUNTRACED. */
#define WAITID_VALID_OPTIONS \
	(WAIT4_VALID_OPTIONS | WEXITED | WNOWAIT)

/*
 * A wait that does not ask for exits: waitid(2) without WEXITED. Kernel
 * only, in a bit neither call accepts from userspace.
 */
#define __WNOEXIT	0x00100000

/* Status of a child that SIGCONT let go on. */
#define WSTATUS_CONTINUED	0xffff

#ifndef WIFEXITED
#define WIFEXITED(status)   (((status) & 0x7f) == 0)
#endif
#ifndef WEXITSTATUS
#define WEXITSTATUS(status) (((status) >> 8) & 0xff)
#endif
#ifndef WIFSIGNALED
#define WIFSIGNALED(status) (((status) & 0x7f) > 0 && ((status) & 0x7f) != 0x7f)
#endif
#ifndef WTERMSIG
#define WTERMSIG(status)    ((status) & 0x7f)
#endif

static inline int ir0_make_wait_status(int exit_code, int exit_signal)
{
	if (exit_signal > 0)
		return exit_signal & 0x7f;
	return (exit_code & 0xff) << 8;
}
