/**
 * IR0 Kernel — Core system software
 * Copyright (C) 2026  Iván Rodriguez
 *
 * This file is part of the IR0 Operating System.
 * Distributed under the terms of the GNU General Public License v3.0.
 * See the LICENSE file in the project root for full license information.
 *
 * File: syslog.c
 * Description: syslog(2) over the kernel log ring (Linux kernel/printk).
 */

/* SPDX-License-Identifier: GPL-3.0-only */

#include "printk_syscalls.h"
#include <ir0/copy_user.h>
#include <ir0/errno.h>
#include <ir0/klog_event.h>
#include <ir0/kmem.h>

/*
 * Linux syslog(2) / klogctl — SYSLOG_ACTION_SIZE_BUFFER and READ_ALL.
 * Ring content comes from klog_read_records (same as /proc/kmsg).
 */
#define IR0_SYSLOG_CLOSE          0
#define IR0_SYSLOG_OPEN           1
#define IR0_SYSLOG_READ           2
#define IR0_SYSLOG_READ_ALL       3
#define IR0_SYSLOG_READ_CLEAR     4
#define IR0_SYSLOG_CLEAR          5
#define IR0_SYSLOG_CONSOLE_OFF    6
#define IR0_SYSLOG_CONSOLE_ON     7
#define IR0_SYSLOG_CONSOLE_LEVEL  8
#define IR0_SYSLOG_SIZE_UNREAD    9
#define IR0_SYSLOG_SIZE_BUFFER    10

#define IR0_SYSLOG_BUF_CAP        16384

int64_t sys_syslog(int type, char *bufp, int len)
{
	char *kbuf;
	int n;

	switch (type)
	{
	case IR0_SYSLOG_CLOSE:
	case IR0_SYSLOG_OPEN:
	case IR0_SYSLOG_CLEAR:
	case IR0_SYSLOG_CONSOLE_OFF:
	case IR0_SYSLOG_CONSOLE_ON:
		return 0;
	case IR0_SYSLOG_CONSOLE_LEVEL:
		if (len < 1 || len > 8)
			return -EINVAL;
		return 0;
	case IR0_SYSLOG_SIZE_BUFFER:
	case IR0_SYSLOG_SIZE_UNREAD:
		return IR0_SYSLOG_BUF_CAP;
	case IR0_SYSLOG_READ:
	case IR0_SYSLOG_READ_ALL:
	case IR0_SYSLOG_READ_CLEAR:
		if (!bufp || len <= 0)
			return -EINVAL;
		if (len > IR0_SYSLOG_BUF_CAP)
			len = IR0_SYSLOG_BUF_CAP;
		kbuf = (char *)kmalloc((size_t)len);
		if (!kbuf)
			return -ENOMEM;
		n = klog_read_records(kbuf, (size_t)len);
		if (n < 0)
		{
			kfree(kbuf);
			return -EIO;
		}
		if (n > 0 && copy_to_user(bufp, kbuf, (size_t)n) != 0)
		{
			kfree(kbuf);
			return -EFAULT;
		}
		kfree(kbuf);
		return n;
	default:
		return -EINVAL;
	}
}
