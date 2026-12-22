/**
 * IR0 Kernel — Core system software
 * Copyright (C) 2026  Iván Rodriguez
 *
 * This file is part of the IR0 Operating System.
 * Distributed under the terms of the GNU General Public License v3.0.
 * See the LICENSE file in the project root for full license information.
 *
 * File: stream_buf.c
 * Description: The received bytes of a stream socket
 */

/* SPDX-License-Identifier: GPL-3.0-only */
#include "stream_buf.h"
#include "scm.h"
#include <ir0/errno.h>
#include <ir0/kmem.h>
#include <string.h>

#define STREAM_CHUNK_SIZE 4096U
/*
 * One mebibyte. A writer that queues a burst larger than this waits for its
 * reader, so two peers that both do must read meanwhile.
 */
#define STREAM_CHUNKS_MAX 256U

struct stream_chunk
{
	struct stream_chunk *next;
	unsigned int start;
	unsigned int end;
	int sealed;       /* nothing is appended: descriptors came with it */
	int message_end;  /* the last chunk of the message that brought them */
	struct scm_rights *rights;
	struct ucred cred; /* who wrote it */
	char data[STREAM_CHUNK_SIZE];
};

static int stream_cred_eq(const struct ucred *a, const struct ucred *b)
{
	return a->pid == b->pid && a->uid == b->uid && a->gid == b->gid;
}

/* Bytes of @cred may go at the end of @c. */
static int stream_chunk_room(const struct stream_chunk *c,
			     const struct ucred *cred)
{
	return c && !c->sealed && c->end < STREAM_CHUNK_SIZE &&
	       stream_cred_eq(&c->cred, cred);
}

int stream_buf_writable(const struct stream_buf *b)
{
	return b->chunks < STREAM_CHUNKS_MAX;
}

static struct stream_chunk *stream_chunk_add(struct stream_buf *b)
{
	struct stream_chunk *c;

	if (b->chunks >= STREAM_CHUNKS_MAX)
		return NULL;
	c = kmalloc(sizeof(*c));
	if (!c)
		return NULL;
	memset(c, 0, offsetof(struct stream_chunk, data));
	if (b->tail)
		b->tail->next = c;
	else
		b->head = c;
	b->tail = c;
	b->chunks++;
	return c;
}

ssize_t stream_buf_write(struct stream_buf *b, const void *data, size_t len,
			 struct scm_rights **rights, const struct ucred *cred)
{
	static const struct ucred nobody;
	struct scm_rights *fds = rights ? *rights : NULL;
	size_t done = 0;

	if (!cred)
		cred = &nobody;
	while (done < len)
	{
		struct stream_chunk *c = b->tail;
		size_t take = len - done;

		if (!stream_chunk_room(c, cred) || (fds && done == 0))
		{
			c = stream_chunk_add(b);
			if (c)
				c->cred = *cred;
		}
		if (!c)
			break;
		if (fds && done == 0)
		{
			c->rights = fds;
			*rights = NULL;
		}
		if (take > STREAM_CHUNK_SIZE - c->end)
			take = STREAM_CHUNK_SIZE - c->end;
		memcpy(c->data + c->end, (const char *)data + done, take);
		c->end += (unsigned int)take;
		b->bytes += take;
		done += take;
	}
	if (fds && done)
	{
		b->tail->sealed = 1;
		b->tail->message_end = 1;
	}
	if (done == 0 && len && stream_buf_writable(b))
		return -ENOMEM;
	return (ssize_t)done;
}

ssize_t stream_buf_read(struct stream_buf *b, struct iov_iter *iter, int peek,
			struct scm_rights **rights, struct ucred *cred)
{
	struct stream_chunk *c = b->head;
	size_t done = 0;

	*rights = NULL;
	if (cred && c)
		*cred = c->cred;
	while (c && iov_iter_count(iter))
	{
		struct stream_chunk *next = c->next;
		size_t have = c->end - c->start;
		size_t take = have;
		size_t n;
		int last;

		/* One set of descriptors in a receive. */
		if (c->rights && *rights)
			break;
		if (cred && !stream_cred_eq(&c->cred, cred))
			break;
		if (take > iov_iter_count(iter))
			take = iov_iter_count(iter);
		n = copy_to_iter(c->data + c->start, take, iter);
		if (n == 0)
			return done ? (ssize_t)done : -EFAULT;
		done += n;
		if (c->rights)
		{
			*rights = peek ? scm_rights_dup(c->rights) : c->rights;
			if (!peek)
				c->rights = NULL;
		}
		last = *rights && c->message_end;
		if (!peek)
		{
			c->start += (unsigned int)n;
			b->bytes -= n;
			if (c->start == c->end)
			{
				b->head = next;
				if (!next)
					b->tail = NULL;
				b->chunks--;
				kfree(c);
			}
		}
		if (n < have || last)
			break;
		c = next;
	}
	return (ssize_t)done;
}

void stream_buf_for_each_rights(const struct stream_buf *b,
				void (*fn)(const struct scm_rights *r, void *arg),
				void *arg)
{
	const struct stream_chunk *c;

	for (c = b->head; c; c = c->next)
	{
		if (c->rights)
			fn(c->rights, arg);
	}
}

void stream_buf_take_rights(struct stream_buf *b, struct scm_rights **list)
{
	struct stream_chunk *c;

	for (c = b->head; c; c = c->next)
	{
		if (!c->rights)
			continue;
		c->rights->next = *list;
		*list = c->rights;
		c->rights = NULL;
	}
}

void stream_buf_purge(struct stream_buf *b)
{
	struct stream_chunk *c = b->head;

	memset(b, 0, sizeof(*b));
	while (c)
	{
		struct stream_chunk *next = c->next;

		scm_rights_put(c->rights);
		kfree(c);
		c = next;
	}
}
