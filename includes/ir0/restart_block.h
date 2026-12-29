/* SPDX-License-Identifier: GPL-3.0-only */
/**
 * IR0 Kernel — Core system software
 * Copyright (C) 2026  Iván Rodriguez
 *
 * File: restart_block.h
 * Description: How a system call that waits for a time goes on after a signal
 *              without a handler (Linux linux/restart_block.h): its arguments
 *              would begin the whole wait again.
 */

#pragma once

#include <stdint.h>

struct pollfd;

/*
 * What restart_syscall(2) does for this task. @fn gets a copy, and the task's
 * is empty by then: a call that is to go on again arms it again. NULL: EINTR.
 */
struct restart_block
{
	int64_t (*fn)(const struct restart_block *restart);
	uint64_t deadline;	/* on the monotonic clock */
	union
	{
		struct
		{
			void *rem;	/* a struct timespec of the program */
			int time32;	/* whose seconds have 32 bits */
		} nanosleep;
		struct
		{
			int *uaddr;
			int val;
			unsigned int flags;
			uint32_t bitset;
		} futex;
		struct
		{
			struct pollfd *fds;
			unsigned int nfds;
		} poll;
	};
};

/* The result of a call that goes on by @restart when no handler runs. */
int64_t set_restart_block(const struct restart_block *restart);
