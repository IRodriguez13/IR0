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
#include <linux/capability.h>
#include <ir0/capability.h>
#include <ir0/copy_user.h>
#include <ir0/errno.h>
#include <ir0/klog_event.h>
#include <ir0/kmem.h>
#include <ir0/mutex.h>
#include <ir0/printk.h>
#include <ir0/process.h>
#include <ir0/sched.h>
#include <ir0/signals.h>
#include <ir0/wait.h>
#include <string.h>

/* syslog(2) actions (Linux include/linux/syslog.h, not a uapi header). */
#define SYSLOG_ACTION_CLOSE		0
#define SYSLOG_ACTION_OPEN		1
#define SYSLOG_ACTION_READ		2
#define SYSLOG_ACTION_READ_ALL		3
#define SYSLOG_ACTION_READ_CLEAR	4
#define SYSLOG_ACTION_CLEAR		5
#define SYSLOG_ACTION_CONSOLE_OFF	6
#define SYSLOG_ACTION_CONSOLE_ON	7
#define SYSLOG_ACTION_CONSOLE_LEVEL	8
#define SYSLOG_ACTION_SIZE_UNREAD	9
#define SYSLOG_ACTION_SIZE_BUFFER	10

/* What SIZE_BUFFER reports: room for a full ring of ordinary lines. */
#define SYSLOG_BUF_SIZE (1 << 17)
/* "<191>[12345.123456] COMPONENT: text\n" at its longest. */
#define SYSLOG_LINE_MAX 168

/*
 * What SYSLOG_ACTION_READ took so far: the next record, and the bytes of it
 * already given to a reader with a short buffer; and where the log starts
 * after a SYSLOG_ACTION_CLEAR.
 */
static DEFINE_MUTEX(syslog_lock);
static uint64_t syslog_seq;
static size_t syslog_partial;
static uint64_t syslog_clear_seq;

static size_t syslog_render(const klog_record_t *rec, char *line)
{
	uint64_t usec = rec->timestamp_ns / 1000U;
	int n;

	/* Who speaks, for the kernel; a program says it in its text. */
	n = snprintf(line, SYSLOG_LINE_MAX, "<%u>[%5llu.%06u] %s%s%s\n",
		     (unsigned int)rec->prio,
		     (unsigned long long)(usec / 1000000U),
		     (unsigned int)(usec % 1000000U),
		     rec->prio >> 3 ? "" : rec->component,
		     rec->prio >> 3 ? "" : ": ", rec->message);
	return n < SYSLOG_LINE_MAX ? (size_t)n : SYSLOG_LINE_MAX - 1;
}

/* The newest whole records that fit, since the last clear. syslog_lock held. */
static int syslog_print_all(char *buf, size_t size)
{
	char line[SYSLOG_LINE_MAX];
	uint64_t end = klog_next_sequence();
	klog_record_t rec;
	size_t total = 0;
	size_t off = 0;
	uint64_t seq;

	for (seq = syslog_clear_seq;
	     klog_get_record(seq, &rec) && rec.sequence < end;
	     seq = rec.sequence + 1)
		total += syslog_render(&rec, line);
	/* Too long: drop the oldest ones. */
	for (seq = syslog_clear_seq;
	     klog_get_record(seq, &rec) && rec.sequence < end;
	     seq = rec.sequence + 1)
	{
		size_t len = syslog_render(&rec, line);

		if (total > size)
		{
			total -= len;
			continue;
		}
		if (len > size - off)
			break;
		memcpy(buf + off, line, len);
		off += len;
	}
	return (int)off;
}

uint64_t syslog_clear_sequence(void)
{
	uint64_t seq;

	mutex_lock(&syslog_lock);
	seq = syslog_clear_seq;
	mutex_unlock(&syslog_lock);
	return seq > klog_first_sequence() ? seq : klog_first_sequence();
}

/* Until the record @seq is written: 0, or -ERESTARTSYS for a signal. */
static int syslog_wait(uint64_t seq)
{
	struct wait_queue_entry entry;
	int ret = 0;

	init_waitqueue_entry(&entry, process_get_current());
	add_wait_queue(&klog_wait, &entry);
	for (;;)
	{
		set_current_state(PROCESS_BLOCKED);
		if (seq < klog_next_sequence())
			break;
		if (signal_pending(process_get_current()))
		{
			ret = -ERESTARTSYS;
			break;
		}
		schedule();
	}
	__set_current_state(PROCESS_RUNNING);
	remove_wait_queue(&klog_wait, &entry);
	return ret;
}

/* Sleep until there is a record nobody read, then give and consume it. */
static int64_t syslog_read(char *bufp, size_t size)
{
	char line[SYSLOG_LINE_MAX];
	klog_record_t rec;
	size_t done = 0;
	uint64_t seq;

	for (;;)
	{
		mutex_lock(&syslog_lock);
		if (klog_get_record(syslog_seq, &rec))
			break;
		seq = syslog_seq;
		mutex_unlock(&syslog_lock);
		if (syslog_wait(seq) != 0)
			return -ERESTARTSYS;
	}
	do
	{
		size_t len = syslog_render(&rec, line);
		size_t n;

		if (rec.sequence != syslog_seq)
			syslog_partial = 0;
		n = len - syslog_partial;
		if (n > size - done)
			n = size - done;
		if (copy_to_user(bufp + done, line + syslog_partial, n) != 0)
		{
			mutex_unlock(&syslog_lock);
			return done ? (int64_t)done : -EFAULT;
		}
		done += n;
		syslog_seq = rec.sequence;
		syslog_partial += n;
		if (syslog_partial < len)
			break;
		syslog_seq++;
		syslog_partial = 0;
	} while (done < size && klog_get_record(syslog_seq, &rec));
	mutex_unlock(&syslog_lock);
	return (int64_t)done;
}

static int64_t syslog_read_all(char *bufp, size_t size, int clear)
{
	char *kbuf;
	int64_t ret;
	int n;

	if (size > SYSLOG_BUF_SIZE)
		size = SYSLOG_BUF_SIZE;
	kbuf = kmalloc(size);
	if (!kbuf)
		return -ENOMEM;
	mutex_lock(&syslog_lock);
	n = syslog_print_all(kbuf, size);
	if (clear)
		syslog_clear_seq = klog_next_sequence();
	mutex_unlock(&syslog_lock);
	ret = copy_to_user(bufp, kbuf, (size_t)n) == 0 ? n : -EFAULT;
	kfree(kbuf);
	return ret;
}

static int64_t syslog_size_unread(void)
{
	char line[SYSLOG_LINE_MAX];
	klog_record_t rec;
	int64_t total = 0;
	uint64_t seq;

	mutex_lock(&syslog_lock);
	for (seq = syslog_seq; klog_get_record(seq, &rec);
	     seq = rec.sequence + 1)
		total += (int64_t)syslog_render(&rec, line);
	total -= (int64_t)syslog_partial;
	mutex_unlock(&syslog_lock);
	return total > 0 ? total : 0;
}

int64_t sys_syslog(int type, char *bufp, int len)
{
	/* Linux check_syslog_permissions() with dmesg_restrict 0. */
	if (type != SYSLOG_ACTION_READ_ALL &&
	    type != SYSLOG_ACTION_SIZE_BUFFER && !capable(CAP_SYSLOG))
		return -EPERM;

	switch (type)
	{
	case SYSLOG_ACTION_READ:
	case SYSLOG_ACTION_READ_ALL:
	case SYSLOG_ACTION_READ_CLEAR:
		if (!bufp || len < 0)
			return -EINVAL;
		if (len == 0)
			return 0;
		if (!access_ok(bufp, (size_t)len))
			return -EFAULT;
		if (type == SYSLOG_ACTION_READ)
			return syslog_read(bufp, (size_t)len);
		return syslog_read_all(bufp, (size_t)len,
				       type == SYSLOG_ACTION_READ_CLEAR);
	case SYSLOG_ACTION_CLEAR:
		mutex_lock(&syslog_lock);
		syslog_clear_seq = klog_next_sequence();
		mutex_unlock(&syslog_lock);
		return 0;
	case SYSLOG_ACTION_CONSOLE_LEVEL:
		return len < 1 || len > 8 ? -EINVAL : 0;
	case SYSLOG_ACTION_SIZE_UNREAD:
		return syslog_size_unread();
	case SYSLOG_ACTION_SIZE_BUFFER:
		return SYSLOG_BUF_SIZE;
	/* The serial console always prints every record. */
	case SYSLOG_ACTION_CLOSE:
	case SYSLOG_ACTION_OPEN:
	case SYSLOG_ACTION_CONSOLE_OFF:
	case SYSLOG_ACTION_CONSOLE_ON:
		return 0;
	default:
		return -EINVAL;
	}
}
