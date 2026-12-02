/* SPDX-License-Identifier: GPL-3.0-only */
/**
 * IR0 Kernel — Core system software
 * Copyright (C) 2025  Iván Rodriguez
 *
 * File: pipe.c
 * Description: IPC pipes — refcount, EOF/EPIPE, KTM lifecycle events
 */

#include <ir0/pipe.h>
#include <ir0/spinlock.h>
#include <ir0/kmem.h>
#include <ir0/errno.h>
#include <ir0/ktm/event.h>
#include <ir0/ktm/fault.h>
#include <string.h>
#include <config.h>
#include <ir0/files_struct.h>
#include <ir0/inode.h>

/* Guards pipe ids, end counts and ring state. */
static ir0_spinlock_t pipe_lock;

static uint64_t pipe_stats_created;
static uint64_t pipe_stats_destroyed;
static uint64_t pipe_next_id = 1;

void pipe_stats_get(uint64_t *created, uint64_t *destroyed)
{
	if (created)
		*created = pipe_stats_created;
	if (destroyed)
		*destroyed = pipe_stats_destroyed;
}

static void pipe_free(pipe_t *pipe)
{
	kfree(pipe->pkt_len);
	kfree(pipe->buffer);
	kfree(pipe);
}

pipe_t *pipe_create(void)
{
	pipe_t *pipe;

	if (KTM_FAULT_HIT("pipe.create"))
		return NULL;

	pipe = kmalloc(sizeof(pipe_t));
	if (!pipe)
		return NULL;

	memset(pipe, 0, sizeof(*pipe));
	pipe->size = PIPE_SIZE;
	pipe->buffer = kmalloc(pipe->size);
	if (!pipe->buffer)
	{
		kfree(pipe);
		return NULL;
	}
	{
		unsigned long irq_flags;

		irq_flags = ir0_spin_lock_irqsave(&pipe_lock);
		pipe->pipe_id = pipe_next_id++;
		ir0_spin_unlock_irqrestore(&pipe_lock, irq_flags);
	}
	pipe_stats_created++;
	ktm_event_emit4(KTM_EVENT_PIPE_CREATE, KTM_SUBSYS_IPC, pipe->pipe_id, 0, 0, 0);
	return pipe;
}

/*
 * Register one open fd slot on @end (0 read, 1 write).
 * Called from pipe2 install, dup/dup2, and fork inheritance.
 */
void pipe_acquire_end(pipe_t *pipe, int end)
{
	unsigned long irq_flags;

	if (!pipe)
		return;

	if (end != 0 && end != 1)
		return;

	irq_flags = ir0_spin_lock_irqsave(&pipe_lock);
	pipe->fd_refs++;
	if (end == 0)
	{
		pipe->r_counter++;
		pipe->readers++;
		if (pipe->inode)
			pipe->closed_read = 0;
	}
	else
	{
		pipe->w_counter++;
		pipe->writers++;
		if (pipe->inode)
			pipe->closed_write = 0;
	}
	ir0_spin_unlock_irqrestore(&pipe_lock, irq_flags);

	ktm_event_emit4(KTM_EVENT_PIPE_END_ACQUIRE, KTM_SUBSYS_IPC,
			pipe->pipe_id, (uint64_t)(uint32_t)end,
			(uint64_t)(uint32_t)pipe->readers,
			(uint64_t)(uint32_t)pipe->writers);

	if (pipe->inode)
	{
		extern void pipe_wake_all(pipe_t *p);

		pipe_wake_all(pipe);
	}
}

int pipe_named_peer_is_open(pipe_t *pipe, int end)
{
	unsigned long irq_flags;
	int peer;

	if (!pipe || !pipe->inode)
		return 1;
	if (end != 0 && end != 1)
		return 0;

	irq_flags = ir0_spin_lock_irqsave(&pipe_lock);
	if (end == 0)
		peer = (pipe->writers > 0);
	else
		peer = (pipe->readers > 0);
	ir0_spin_unlock_irqrestore(&pipe_lock, irq_flags);
	return peer;
}

unsigned int pipe_partner_count(pipe_t *pipe, int end)
{
	unsigned long irq_flags;
	unsigned int n;

	irq_flags = ir0_spin_lock_irqsave(&pipe_lock);
	n = end == 0 ? pipe->w_counter : pipe->r_counter;
	ir0_spin_unlock_irqrestore(&pipe_lock, irq_flags);
	return n;
}

int pipe_read(pipe_t *pipe, void *buf, size_t count)
{
	if (!pipe || !buf)
		return -EINVAL;

	/*
	 * Sampling count, draining the ring and updating count must be one
	 * critical section. `pipe->count -= n` is a read-modify-write: preempted
	 * between the load and the store it silently drops a concurrent writer's
	 * increment, count ends up larger than the bytes actually queued, and the
	 * next reader hands userspace that much stale ring content — NUL runs on a
	 * fresh pipe, old bytes on a reused one. Linux serialises the same window
	 * with the pipe mutex; IR0 IPC uses ir0_spinlock (UP: irq-save).
	 * Bounded by the pipe size (4 KiB unless F_SETPIPE_SZ grew it).
	 */
	unsigned long irq_flags;

	irq_flags = ir0_spin_lock_irqsave(&pipe_lock);
	size_t to_read;
	char *dest = (char *)buf;
	size_t bytes_read = 0;
	uint32_t writers_snapshot;
	uint32_t readers_snapshot;
	size_t count_snapshot;

	if (pipe->count == 0)
	{
		writers_snapshot = (uint32_t)pipe->writers;
		readers_snapshot = (uint32_t)pipe->readers;
		count_snapshot = pipe->count;
		ir0_spin_unlock_irqrestore(&pipe_lock, irq_flags);

		if ((int)writers_snapshot <= 0)
		{
			ktm_event_emit4(KTM_EVENT_PIPE_EOF, KTM_SUBSYS_IPC,
					pipe->pipe_id,
					(uint64_t)readers_snapshot,
					(uint64_t)writers_snapshot,
					(uint64_t)count_snapshot);
			return 0;
		}
		ktm_event_emit4(KTM_EVENT_PIPE_READ, KTM_SUBSYS_IPC,
				pipe->pipe_id, (uint64_t)(int64_t)-EAGAIN,
				(uint64_t)writers_snapshot,
				(uint64_t)count_snapshot);
		return -EAGAIN;
	}

	to_read = (count < pipe->count) ? count : pipe->count;
	if (pipe->packet && pipe->pkt_count > 0 &&
	    to_read > pipe->pkt_len[pipe->pkt_head])
		to_read = pipe->pkt_len[pipe->pkt_head];

	while (bytes_read < to_read)
	{
		dest[bytes_read] = pipe->buffer[pipe->read_pos];
		pipe->read_pos = (pipe->read_pos + 1) % pipe->size;
		bytes_read++;
	}

	pipe->count -= bytes_read;
	if (pipe->packet && pipe->pkt_count > 0)
	{
		/* One packet per read; the part left unread is dropped. */
		size_t rest = pipe->pkt_len[pipe->pkt_head] - bytes_read;

		pipe->read_pos = (pipe->read_pos + rest) % pipe->size;
		pipe->count -= rest;
		pipe->pkt_head = (pipe->pkt_head + 1) % pipe_slots(pipe->size);
		pipe->pkt_count--;
	}
	writers_snapshot = (uint32_t)pipe->writers;
	count_snapshot = pipe->count;
	ir0_spin_unlock_irqrestore(&pipe_lock, irq_flags);

	ktm_event_emit4(KTM_EVENT_PIPE_READ, KTM_SUBSYS_IPC, pipe->pipe_id,
			(uint64_t)bytes_read,
			(uint64_t)writers_snapshot,
			(uint64_t)count_snapshot);
	return (int)bytes_read;
}

int pipe_unread(pipe_t *pipe, const void *buf, size_t count)
{
	unsigned long irq_flags;
	const char *src;
	size_t space;
	size_t n;
	size_t i;

	if (!pipe || (!buf && count > 0))
		return -EINVAL;

	src = (const char *)buf;
	irq_flags = ir0_spin_lock_irqsave(&pipe_lock);
	space = pipe_room(pipe);
	n = (count < space) ? count : space;
	/*
	 * Prepend in order. A writer may have reused the space this read
	 * freed; restore only what still fits. The caller still reports
	 * -EFAULT, so userspace retries the bytes that did not fit.
	 */
	for (i = n; i > 0; i--)
	{
		pipe->read_pos = (pipe->read_pos + pipe->size - 1) % pipe->size;
		pipe->buffer[pipe->read_pos] = src[i - 1];
	}
	pipe->count += n;
	if (pipe->packet && n > 0)
	{
		/* The bytes go back as the packet at the head. */
		unsigned int slots = pipe_slots(pipe->size);

		pipe->pkt_head = (pipe->pkt_head + slots - 1) % slots;
		pipe->pkt_len[pipe->pkt_head] = (uint32_t)n;
		pipe->pkt_count++;
	}
	ir0_spin_unlock_irqrestore(&pipe_lock, irq_flags);
	return (int)n;
}

int pipe_write(pipe_t *pipe, const void *buf, size_t count)
{
	if (!pipe || !buf)
		return -EINVAL;

	/* Same critical section as pipe_read: see the comment there. */
	unsigned long irq_flags;

	irq_flags = ir0_spin_lock_irqsave(&pipe_lock);
	size_t space;
	size_t to_write;
	const char *src = (const char *)buf;
	size_t bytes_written = 0;
	uint32_t readers_snapshot;
	uint32_t writers_snapshot;
	size_t count_snapshot;

	if (pipe->readers <= 0)
	{
		readers_snapshot = (uint32_t)pipe->readers;
		writers_snapshot = (uint32_t)pipe->writers;
		count_snapshot = pipe->count;
		ir0_spin_unlock_irqrestore(&pipe_lock, irq_flags);

		ktm_event_emit4(KTM_EVENT_PIPE_EPIPE, KTM_SUBSYS_IPC, pipe->pipe_id,
				(uint64_t)readers_snapshot,
				(uint64_t)writers_snapshot,
				(uint64_t)count_snapshot);
		return -EPIPE;
	}

	space = pipe_room(pipe);
	if (space == 0)
	{
		ir0_spin_unlock_irqrestore(&pipe_lock, irq_flags);
		return -EAGAIN;
	}

	/*
	 * Linux pipe(7): writes of ≤ PIPE_BUF are atomic. If the whole
	 * request does not fit, do not emit a short write — return -EAGAIN
	 * so blocking callers wait and O_NONBLOCK surfaces EAGAIN.
	 * Requests larger than PIPE_BUF may partial-write (Linux).
	 */
	if (count <= (size_t)PIPE_BUF && space < count)
	{
		ir0_spin_unlock_irqrestore(&pipe_lock, irq_flags);
		return -EAGAIN;
	}

	to_write = (count < space) ? count : space;
	/* A packet holds at most one slot; longer writes become several. */
	if (pipe->packet && to_write > PIPE_SLOT_SIZE)
		to_write = PIPE_SLOT_SIZE;

	while (bytes_written < to_write)
	{
		pipe->buffer[pipe->write_pos] = src[bytes_written];
		pipe->write_pos = (pipe->write_pos + 1) % pipe->size;
		bytes_written++;
	}

	pipe->count += bytes_written;
	if (pipe->packet)
	{
		unsigned int slots = pipe_slots(pipe->size);

		pipe->pkt_len[(pipe->pkt_head + pipe->pkt_count) % slots] =
			(uint32_t)bytes_written;
		pipe->pkt_count++;
	}
	readers_snapshot = (uint32_t)pipe->readers;
	count_snapshot = pipe->count;
	ir0_spin_unlock_irqrestore(&pipe_lock, irq_flags);

	ktm_event_emit4(KTM_EVENT_PIPE_WRITE, KTM_SUBSYS_IPC, pipe->pipe_id,
			(uint64_t)bytes_written,
			(uint64_t)readers_snapshot,
			(uint64_t)count_snapshot);

	return (int)bytes_written;
}

static void pipe_try_destroy(pipe_t *pipe)
{
	unsigned long irq_flags;
	int destroy = 0;

	if (!pipe)
		return;

	irq_flags = ir0_spin_lock_irqsave(&pipe_lock);
	if (pipe->fd_refs == 0 && pipe->wait_refs == 0)
	{
		destroy = 1;
		/* The last end of a FIFO closed: the next open starts afresh. */
		if (pipe->inode && pipe->inode->i_pipe == pipe)
			pipe->inode->i_pipe = NULL;
	}
	ir0_spin_unlock_irqrestore(&pipe_lock, irq_flags);

	if (!destroy)
		return;

	iput(pipe->inode);
	pipe_stats_destroyed++;
	pipe_free(pipe);
}

pipe_t *pipe_fifo_get(struct inode *inode)
{
	unsigned long irq_flags;
	pipe_t *fresh = NULL;
	pipe_t *pipe;

	for (;;)
	{
		irq_flags = ir0_spin_lock_irqsave(&pipe_lock);
		pipe = inode->i_pipe;
		if (!pipe && fresh)
		{
			inode->i_pipe = fresh;
			pipe = fresh;
			fresh = NULL;
		}
		if (pipe)
			pipe->wait_refs++;
		ir0_spin_unlock_irqrestore(&pipe_lock, irq_flags);
		if (pipe)
			break;
		fresh = pipe_create();
		if (!fresh)
			return NULL;
		ihold(inode);
		fresh->inode = inode;
	}
	if (fresh)
	{
		iput(fresh->inode);
		pipe_stats_destroyed++;
		pipe_free(fresh);
	}
	return pipe;
}

void pipe_wait_enter(pipe_t *pipe)
{
	unsigned long irq_flags;

	if (!pipe)
		return;

	irq_flags = ir0_spin_lock_irqsave(&pipe_lock);
	pipe->wait_refs++;
	ir0_spin_unlock_irqrestore(&pipe_lock, irq_flags);
}

void pipe_wait_leave(pipe_t *pipe)
{
	unsigned long irq_flags;

	if (!pipe)
		return;

	irq_flags = ir0_spin_lock_irqsave(&pipe_lock);
	if (pipe->wait_refs > 0)
		pipe->wait_refs--;
	ir0_spin_unlock_irqrestore(&pipe_lock, irq_flags);

	pipe_try_destroy(pipe);
}

void pipe_close_end(pipe_t *pipe, int end)
{
	int last_fd = 0;
	unsigned long irq_flags;

	if (!pipe)
		return;

	if (end != 0 && end != 1)
		return;

	irq_flags = ir0_spin_lock_irqsave(&pipe_lock);
	if (end == 0)
	{
		if (pipe->readers > 0)
			pipe->readers--;
		if (!pipe->closed_read)
			pipe->closed_read = 1;
	}
	else
	{
		if (pipe->writers > 0)
			pipe->writers--;
		if (!pipe->closed_write)
			pipe->closed_write = 1;
	}

	if (pipe->fd_refs > 0)
	{
		pipe->fd_refs--;
		last_fd = (pipe->fd_refs == 0);
	}
	ir0_spin_unlock_irqrestore(&pipe_lock, irq_flags);

	ktm_event_emit4(KTM_EVENT_PIPE_END_CLOSE, KTM_SUBSYS_IPC, pipe->pipe_id,
			(uint64_t)(uint32_t)end,
			(uint64_t)(uint32_t)pipe->readers,
			(uint64_t)(uint32_t)pipe->writers);

	/*
	 * Wake waiters while pipe_t is still alive. Destruction is deferred
	 * until fd_refs==0 and wait_refs==0 (pipe_wait_leave).
	 */
	{
		extern void pipe_wake_all(pipe_t *p);

		pipe_wake_all(pipe);
	}

	if (last_fd)
		pipe_try_destroy(pipe);
}

void pipe_ktm_note_read_sleep(pipe_t *pipe)
{
	if (!pipe)
		return;

	ktm_event_emit4(KTM_EVENT_BLOCK, KTM_SUBSYS_IPC, pipe->pipe_id, 0,
			(uint64_t)(uint32_t)pipe->writers, pipe->count);
}

void pipe_ktm_note_read_wake(pipe_t *pipe)
{
	if (!pipe)
		return;

	ktm_event_emit4(KTM_EVENT_PIPE_WAKE, KTM_SUBSYS_IPC, pipe->pipe_id, 0,
			(uint64_t)(uint32_t)pipe->writers,
			(uint64_t)pipe->count);
}

void pipe_ktm_note_write_wake(pipe_t *pipe)
{
	if (!pipe)
		return;

	ktm_event_emit4(KTM_EVENT_PIPE_WAKE, KTM_SUBSYS_IPC, pipe->pipe_id, 1,
			(uint64_t)(uint32_t)pipe->readers,
			(uint64_t)pipe->count);
}

void pipe_abort_unopened(pipe_t *pipe)
{
	if (!pipe)
		return;

	pipe_stats_destroyed++;
	pipe_free(pipe);
}

int pipe_set_packet(pipe_t *pipe)
{
	if (!pipe)
		return -EINVAL;
	pipe->pkt_len = kmalloc(pipe_slots(pipe->size) * sizeof(uint32_t));
	if (!pipe->pkt_len)
		return -ENOMEM;
	pipe->packet = 1;
	return 0;
}

/*
 * pipe_set_size - Linux pipe_set_size(): @size rounds up to a power of two
 * of at least one slot; above PIPE_MAX_SIZE needs privilege (EPERM), and
 * a size that cannot hold what is queued is EBUSY.
 */
long pipe_set_size(pipe_t *pipe, unsigned long size, int privileged)
{
	unsigned long irq_flags;
	size_t new_size = PIPE_SLOT_SIZE;
	char *buf;
	uint32_t *pkt = NULL;
	char *old_buf;
	uint32_t *old_pkt;
	size_t i;

	if (!pipe)
		return -EINVAL;
	if (size > (1UL << 31))
		return -EINVAL;
	while (new_size < size)
		new_size <<= 1;
	if (new_size > PIPE_MAX_SIZE && !privileged)
		return -EPERM;

	buf = kmalloc(new_size);
	if (!buf)
		return -ENOMEM;
	if (pipe->packet)
	{
		pkt = kmalloc(pipe_slots(new_size) * sizeof(uint32_t));
		if (!pkt)
		{
			kfree(buf);
			return -ENOMEM;
		}
	}

	irq_flags = ir0_spin_lock_irqsave(&pipe_lock);
	if (pipe->count > new_size ||
	    (pipe->packet && pipe->pkt_count > pipe_slots(new_size)))
	{
		ir0_spin_unlock_irqrestore(&pipe_lock, irq_flags);
		kfree(pkt);
		kfree(buf);
		return -EBUSY;
	}
	for (i = 0; i < pipe->count; i++)
		buf[i] = pipe->buffer[(pipe->read_pos + i) % pipe->size];
	for (i = 0; pkt && i < pipe->pkt_count; i++)
		pkt[i] = pipe->pkt_len[(pipe->pkt_head + i) %
				       pipe_slots(pipe->size)];
	old_buf = pipe->buffer;
	old_pkt = pipe->pkt_len;
	pipe->buffer = buf;
	pipe->size = new_size;
	pipe->read_pos = 0;
	pipe->write_pos = pipe->count % new_size;
	if (pkt)
	{
		pipe->pkt_len = pkt;
		pipe->pkt_head = 0;
	}
	ir0_spin_unlock_irqrestore(&pipe_lock, irq_flags);
	kfree(old_buf);
	if (pkt)
		kfree(old_pkt);
	return (long)new_size;
}
