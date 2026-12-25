/* SPDX-License-Identifier: GPL-3.0-only */
/**
 * IR0 Kernel — Core system software
 * Copyright (C) 2026  Iván Rodriguez
 *
 * File: kmsg.c
 * Description: /dev/kmsg (Linux Documentation/ABI/testing/dev-kmsg): every
 *              open has a position of its own in the log, and every read
 *              returns one record.
 */

#include <ir0/copy_user.h>
#include <ir0/errno.h>
#include <ir0/fcntl.h>
#include <ir0/file.h>
#include <ir0/kmem.h>
#include <ir0/ktm/klog.h>
#include <ir0/mutex.h>
#include <ir0/poll.h>
#include <ir0/printk.h>
#include <string.h>

/* "pri,seq,usec,flag;" and a text where every byte may become "\xNN". */
#define KMSG_LINE_MAX 640
/* Linux PRINTKRB_RECORD_MAX: a longer write is EINVAL. */
#define KMSG_WRITE_MAX 1024
/* syslog(3): the facility of a message from userspace. */
#define LOG_USER 1U

/* One open of /dev/kmsg. */
struct kmsg_reader
{
	struct mutex lock;
	uint64_t seq;		/* the record the next read returns */
};

static size_t kmsg_escape(char *out, size_t size, const char *text)
{
	static const char hex[] = "0123456789abcdef";
	size_t off = 0;

	for (; *text && off + 4 < size; text++)
	{
		unsigned char c = (unsigned char)*text;

		if (c >= ' ' && c < 127 && c != '\\')
		{
			out[off++] = (char)c;
			continue;
		}
		out[off++] = '\\';
		out[off++] = 'x';
		out[off++] = hex[c >> 4];
		out[off++] = hex[c & 15];
	}
	return off;
}

static size_t kmsg_format(char *line, size_t size, const klog_record_t *rec)
{
	size_t off;

	off = (size_t)snprintf(line, size, "%u,%llu,%llu,-;",
			       (unsigned int)rec->prio,
			       (unsigned long long)rec->sequence,
			       (unsigned long long)(rec->timestamp_ns / 1000U));
	/* Who speaks, for the kernel; a program says it in its text. */
	if (rec->prio >> 3 == 0)
	{
		off += kmsg_escape(line + off, size - off, rec->component);
		line[off++] = ':';
		line[off++] = ' ';
	}
	off += kmsg_escape(line + off, size - off - 1, rec->message);
	line[off++] = '\n';
	return off;
}

static int64_t kmsg_read(struct file *f, void *buf, size_t count)
{
	struct kmsg_reader *reader = f->private_data;
	klog_record_t rec;
	char line[KMSG_LINE_MAX];
	int64_t ret;
	size_t len;

	for (;;)
	{
		mutex_lock(&reader->lock);
		if (klog_get_record(reader->seq, &rec))
			break;
		mutex_unlock(&reader->lock);
		if (file_nonblock(f))
			return -EAGAIN;
		ret = file_wait_event(f, POLLIN, 0);
		if (ret < 0)
			return ret;
	}
	if (rec.sequence != reader->seq)
	{
		/* Overwritten before it was read: say so, then go on. */
		reader->seq = rec.sequence;
		ret = -EPIPE;
		goto out;
	}
	len = kmsg_format(line, sizeof(line), &rec);
	ret = -EINVAL;
	if (len > count)
		goto out;
	reader->seq = rec.sequence + 1;
	ret = copy_to_user(buf, line, len) == 0 ? (int64_t)len : -EFAULT;
out:
	mutex_unlock(&reader->lock);
	return ret;
}

/* "<N>text": N is syslog(3)'s priority; without it, LOG_USER | LOG_WARNING. */
static int64_t kmsg_write(struct file *f, const void *buf, size_t count)
{
	char text[KMSG_WRITE_MAX + 1];
	unsigned int prio = LOG_USER << 3 | 4U;
	char *msg = text;
	size_t len = count;

	(void)f;
	if (count > KMSG_WRITE_MAX)
		return -EINVAL;
	if (copy_from_user(text, buf, count) != 0)
		return -EFAULT;
	while (len && (text[len - 1] == '\n' || text[len - 1] == '\r'))
		len--;
	text[len] = '\0';
	if (text[0] == '<')
	{
		unsigned int n = 0;
		char *p = text + 1;

		while (*p >= '0' && *p <= '9' && n < 1024U)
			n = n * 10U + (unsigned int)(*p++ - '0');
		if (*p == '>' && p != text + 1)
		{
			prio = n;
			msg = p + 1;
		}
	}
	/* Userspace cannot speak as the kernel. */
	if (prio >> 3 == 0)
		prio |= LOG_USER << 3;
	klog_user(prio, msg);
	return (int64_t)count;
}

static int64_t kmsg_llseek(struct file *f, off_t offset, int whence)
{
	struct kmsg_reader *reader = f->private_data;
	uint64_t seq;

	if (offset != 0)
		return -ESPIPE;
	switch (whence)
	{
	case SEEK_SET:
		seq = klog_first_sequence();
		break;
	case SEEK_DATA:
		seq = syslog_clear_sequence();
		break;
	case SEEK_END:
		seq = klog_next_sequence();
		break;
	default:
		return -EINVAL;
	}
	mutex_lock(&reader->lock);
	reader->seq = seq;
	mutex_unlock(&reader->lock);
	return 0;
}

static unsigned int kmsg_poll(struct file *f, poll_table *pt)
{
	struct kmsg_reader *reader = f->private_data;
	unsigned int mask = POLL_WRITABLE;
	uint64_t seq;

	poll_wait(f, &klog_wait, pt);
	mutex_lock(&reader->lock);
	seq = reader->seq;
	mutex_unlock(&reader->lock);
	if (seq < klog_next_sequence())
		mask |= POLL_READABLE;
	if (seq < klog_first_sequence())
		mask |= POLLERR | POLLPRI;
	return mask;
}

static int kmsg_open(struct file *f)
{
	struct kmsg_reader *reader = kmalloc(sizeof(*reader));

	if (!reader)
		return -ENOMEM;
	mutex_init(&reader->lock);
	reader->seq = klog_first_sequence();
	f->private_data = reader;
	return 0;
}

static void kmsg_release(struct file *f)
{
	kfree(f->private_data);
}

const struct file_operations kmsg_fops = {
	.type = FILE_DEVFS,
	.name = "kmsg",
	.open = kmsg_open,
	.read = kmsg_read,
	.write = kmsg_write,
	.poll = kmsg_poll,
	.llseek = kmsg_llseek,
	.release = kmsg_release,
};
