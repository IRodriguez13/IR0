/**
 * IR0 Kernel — Core system software
 * Copyright (C) 2026  Iván Rodriguez
 *
 * This file is part of the IR0 Operating System.
 * Distributed under the terms of the GNU General Public License v3.0.
 * See the LICENSE file in the project root for full license information.
 *
 * File: stream_buf.h
 * Description: The received bytes of a stream socket
 */

/* SPDX-License-Identifier: GPL-3.0-only */
#pragma once

#include <ir0/types.h>
#include <ir0/uio.h>
#include <stddef.h>

struct scm_rights;
struct ucred;
struct stream_chunk;

/*
 * Bytes in order, in chunks of fixed size, with the descriptors that came
 * with them. The owner's lock is held around every function.
 */
struct stream_buf
{
	struct stream_chunk *head;
	struct stream_chunk *tail;
	size_t bytes;
	unsigned int chunks;
};

/*
 * Append up to @len bytes of @data, with *@rights if not NULL, which is then
 * taken and cleared, from the writer @cred (NULL: nobody in particular).
 * Returns how many, 0 when the buffer is full, or -ENOMEM when not even the
 * first fitted in memory.
 */
ssize_t stream_buf_write(struct stream_buf *b, const void *data, size_t len,
			 struct scm_rights **rights, const struct ucred *cred);
/*
 * Move bytes to @iter: a byte is gone once it is there, and with @peek none
 * is. Stops after the message that brought descriptors, left in *@rights.
 * With @cred, the writer of the first byte goes there and bytes of another
 * writer wait for the next read (Linux: never glue messages from different
 * writers). Returns how many, or -EFAULT when the first one could not be
 * copied.
 */
ssize_t stream_buf_read(struct stream_buf *b, struct iov_iter *iter, int peek,
			struct scm_rights **rights, struct ucred *cred);
/* A write would take something, whatever comes with it. */
int stream_buf_writable(const struct stream_buf *b);
/* @fn on each set of descriptors queued in @b. */
void stream_buf_for_each_rights(const struct stream_buf *b,
				void (*fn)(const struct scm_rights *r, void *arg),
				void *arg);
/*
 * Take every set of descriptors out of @b, the bytes left as they are, and
 * chain them on *@list (by their next). Under the buffer's lock: no fput.
 */
void stream_buf_take_rights(struct stream_buf *b, struct scm_rights **list);
/* Free the bytes and drop the descriptors. May sleep; not under a lock. */
void stream_buf_purge(struct stream_buf *b);
