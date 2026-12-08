/* SPDX-License-Identifier: GPL-3.0-only */
/**
 * IR0 Kernel — Core system software
 * Copyright (C) 2026  Iván Rodriguez
 *
 * This file is part of the IR0 Operating System.
 * Distributed under the terms of the GNU General Public License v3.0.
 * See the LICENSE file in the project root for full license information.
 *
 * File: console_stdin.c
 * Description: Unredirected stdin read
 */

#include <ir0/errno.h>
#include <ir0/console.h>
#include <ir0/copy_user.h>
#include <ir0/kbd.h>
#include <ir0/process.h>
#include <ir0/sched.h>
#include <ir0/clock.h>
#include <ir0/ktm/klog.h>

int64_t syscalls_read_stdio_stdin(void *buf, size_t count)
{
	char kbuf[256];
	size_t max_read = (count < sizeof(kbuf)) ? count : sizeof(kbuf);
	int64_t ret;

	if (!process_get_current() || !buf)
		return -EFAULT;

	ret = ir0_console_read(kbuf, max_read, 0);
	if (ret <= 0)
		return ret;
	if ((size_t)ret > max_read)
	{
		klog_notice_fmt("TTY",
			      "stdin read clamped: ret=%lld max=%zu\n",
			      (long long)ret, max_read);
		ret = (int64_t)max_read;
	}
	if (copy_to_user(buf, kbuf, (size_t)ret) != 0)
		return -EFAULT;
	return ret;
}
