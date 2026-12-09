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
#include <ir0/cred.h>

/* Guards pipe ids, end counts, ring state and the per-user charges. */
static ir0_spinlock_t pipe_lock = IR0_SPINLOCK_INIT(IR0_LOCK_SUBSYS);

static uint64_t pipe_stats_created;
static uint64_t pipe_stats_destroyed;
static uint64_t pipe_next_id = 1;

unsigned int pipe_max_size = PIPE_MAX_SIZE;
/* Linux: PIPE_DEF_BUFFERS * INR_OPEN_CUR, 1024 default-size pipes. */
unsigned long pipe_user_pages_soft = PIPE_DEF_BUFFERS * 1024UL;
unsigned long pipe_user_pages_hard;

/*
 * Slots charged to each user (Linux user_struct->pipe_bufs). A row with no
 * slots is free; past PIPE_USERS_MAX users the last row is shared.
 */
#define PIPE_USERS_MAX 64

static struct pipe_user
{
	uid_t uid;
	unsigned long bufs;
} pipe_users[PIPE_USERS_MAX];

void pipe_stats_get(uint64_t *created, uint64_t *destroyed)
{
	if (created)
		*created = pipe_stats_created;
	if (destroyed)
		*destroyed = pipe_stats_destroyed;
}

/*
 * account_pipe_buffers - With pipe_lock held, move @uid's charge from @old
 * to @new slots and return its total (Linux account_pipe_buffers()).
 */
static unsigned long account_pipe_buffers(uid_t uid, unsigned long old,
					  unsigned long new)
{
	struct pipe_user *u = NULL;
	struct pipe_user *spare = NULL;
	size_t i;

	for (i = 0; i < PIPE_USERS_MAX && !u; i++)
	{
		if (pipe_users[i].bufs && pipe_users[i].uid == uid)
			u = &pipe_users[i];
		else if (!pipe_users[i].bufs && !spare)
			spare = &pipe_users[i];
	}
	if (!u)
	{
		u = spare ? spare : &pipe_users[PIPE_USERS_MAX - 1];
		if (spare)
			u->uid = uid;
	}
	u->bufs = (u->bufs > old ? u->bufs - old : 0) + new;
	return u->bufs;
}

static int too_many_pipe_buffers_soft(unsigned long user_bufs)
{
	return pipe_user_pages_soft && user_bufs > pipe_user_pages_soft;
}

static int too_many_pipe_buffers_hard(unsigned long user_bufs)
{
	return pipe_user_pages_hard && user_bufs > pipe_user_pages_hard;
}

/* Linux pipe_is_unprivileged_user(): root ignores the pipe limits. */
static int pipe_is_unprivileged_user(void)
{
	return !ir0_cred_is_root();
}

/* With pipe_lock held: does a queued byte live in page @idx? */
static int pipe_page_in_use(const pipe_t *pipe, size_t idx)
{
	size_t d;

	if (pipe->count == 0)
		return 0;
	d = (idx * PIPE_SLOT_SIZE + pipe->size - pipe->read_pos) % pipe->size;
	return d < pipe->count || d + PIPE_SLOT_SIZE > pipe->size;
}

/*
 * pipe_need_pages - With pipe_lock held (irq state in *@flags), make sure
 * pages back the ring bytes [@pos, @pos + @len). The allocation runs
 * outside the lock: 0 means every page is there and the lock is still
 * held; 1 means the lock was dropped to add a page and the caller must
 * retake it and look again; -ENOMEM means the lock was dropped.
 */
static int pipe_need_pages(pipe_t *pipe, size_t pos, size_t len,
			   unsigned long *flags)
{
	size_t nr = pipe_slots(pipe->size);
	size_t i;
	char *page;

	if (len == 0)
		return 0;
	for (i = pos / PIPE_SLOT_SIZE; i <= (pos + len - 1) / PIPE_SLOT_SIZE; i++)
	{
		size_t idx = i % nr;

		if (pipe->pages[idx])
			continue;
		ir0_spin_unlock_irqrestore(&pipe_lock, *flags);
		page = kmalloc(PIPE_SLOT_SIZE);
		if (!page)
			return -ENOMEM;
		*flags = ir0_spin_lock_irqsave(&pipe_lock);
		if (idx < pipe_slots(pipe->size) && !pipe->pages[idx])
		{
			pipe->pages[idx] = page;
			page = NULL;
		}
		ir0_spin_unlock_irqrestore(&pipe_lock, *flags);
		kfree(page);
		return 1;
	}
	return 0;
}

/*
 * pipe_drop_pages - With pipe_lock held, unhook the pages the ring bytes
 * [@pos, @pos + @len) and the page at @pos + @len used once no queued byte
 * is left in them. They are chained through their first word for
 * pipe_free_pages() to release after the lock.
 */
static char *pipe_drop_pages(pipe_t *pipe, size_t pos, size_t len)
{
	size_t nr = pipe_slots(pipe->size);
	size_t first = pos / PIPE_SLOT_SIZE;
	size_t last = (pos + len) / PIPE_SLOT_SIZE;
	char *list = NULL;
	size_t i;

	if (last - first >= nr)
		last = first + nr - 1;
	for (i = first; i <= last; i++)
	{
		size_t idx = i % nr;
		char *page = pipe->pages[idx];

		if (!page || pipe_page_in_use(pipe, idx))
			continue;
		pipe->pages[idx] = NULL;
		*(char **)page = list;
		list = page;
	}
	return list;
}

static void pipe_free_pages(char *list)
{
	while (list)
	{
		char *next = *(char **)list;

		kfree(list);
		list = next;
	}
}

/* Copy @n bytes into the ring at *@pos, which advances; pages are there. */
static void pipe_ring_put(pipe_t *pipe, size_t *pos, const char *src, size_t n)
{
	while (n > 0)
	{
		size_t off = *pos % PIPE_SLOT_SIZE;
		size_t chunk = PIPE_SLOT_SIZE - off;

		if (chunk > n)
			chunk = n;
		memcpy(pipe->pages[*pos / PIPE_SLOT_SIZE] + off, src, chunk);
		*pos = (*pos + chunk) % pipe->size;
		src += chunk;
		n -= chunk;
	}
}

static void pipe_ring_get(pipe_t *pipe, size_t *pos, char *dst, size_t n)
{
	while (n > 0)
	{
		size_t off = *pos % PIPE_SLOT_SIZE;
		size_t chunk = PIPE_SLOT_SIZE - off;

		if (chunk > n)
			chunk = n;
		memcpy(dst, pipe->pages[*pos / PIPE_SLOT_SIZE] + off, chunk);
		*pos = (*pos + chunk) % pipe->size;
		dst += chunk;
		n -= chunk;
	}
}

static void pipe_free(pipe_t *pipe)
{
	unsigned long irq_flags;
	size_t i;

	irq_flags = ir0_spin_lock_irqsave(&pipe_lock);
	account_pipe_buffers(pipe->user, pipe->nr_accounted, 0);
	ir0_spin_unlock_irqrestore(&pipe_lock, irq_flags);
	for (i = 0; pipe->pages && i < pipe_slots(pipe->size); i++)
		kfree(pipe->pages[i]);
	kfree(pipe->pages);
	kfree(pipe->pkt_len);
	kfree(pipe);
}

/*
 * pipe_create - Linux alloc_pipe_info(): PIPE_DEF_BUFFERS slots (fewer if
 * pipe-max-size is smaller), PIPE_MIN_DEF_BUFFERS once the user passed
 * pipe-user-pages-soft, none past pipe-user-pages-hard. No page yet.
 */
pipe_t *pipe_create(void)
{
	const struct ir0_task_cred *cred = ir0_current_cred();
	int unprivileged = pipe_is_unprivileged_user();
	unsigned long bufs = PIPE_DEF_BUFFERS;
	unsigned long user_bufs;
	unsigned long irq_flags;
	pipe_t *pipe;

	if (KTM_FAULT_HIT("pipe.create"))
		return NULL;

	pipe = kmalloc(sizeof(pipe_t));
	if (!pipe)
		return NULL;

	memset(pipe, 0, sizeof(*pipe));
	pipe->user = cred ? cred->uid : 0;
	if (bufs * PIPE_SLOT_SIZE > pipe_max_size && unprivileged)
		bufs = pipe_max_size / PIPE_SLOT_SIZE;

	irq_flags = ir0_spin_lock_irqsave(&pipe_lock);
	user_bufs = account_pipe_buffers(pipe->user, 0, bufs);
	if (too_many_pipe_buffers_soft(user_bufs) && unprivileged)
	{
		user_bufs = account_pipe_buffers(pipe->user, bufs,
						 PIPE_MIN_DEF_BUFFERS);
		bufs = PIPE_MIN_DEF_BUFFERS;
	}
	if (too_many_pipe_buffers_hard(user_bufs) && unprivileged)
	{
		account_pipe_buffers(pipe->user, bufs, 0);
		ir0_spin_unlock_irqrestore(&pipe_lock, irq_flags);
		kfree(pipe);
		return NULL;
	}
	pipe->nr_accounted = bufs;
	pipe->pipe_id = pipe_next_id++;
	ir0_spin_unlock_irqrestore(&pipe_lock, irq_flags);

	pipe->size = bufs * PIPE_SLOT_SIZE;
	pipe->pages = kcalloc(bufs, sizeof(char *));
	if (!pipe->pages)
	{
		pipe_free(pipe);
		return NULL;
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
	 * Bounded by the pipe size (64 KiB unless F_SETPIPE_SZ changed it).
	 */
	unsigned long irq_flags;

	irq_flags = ir0_spin_lock_irqsave(&pipe_lock);
	size_t to_read;
	size_t start;
	char *dropped;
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

	start = pipe->read_pos;
	pipe_ring_get(pipe, &pipe->read_pos, dest, to_read);
	bytes_read = to_read;

	pipe->count -= bytes_read;
	if (pipe->packet && pipe->pkt_count > 0)
	{
		/* One packet per read; the part left unread is dropped. */
		size_t rest = pipe->pkt_len[pipe->pkt_head] - bytes_read;

		pipe->read_pos = (pipe->read_pos + rest) % pipe->size;
		pipe->count -= rest;
		pipe->pkt_head = (pipe->pkt_head + 1) % pipe_slots(pipe->size);
		pipe->pkt_count--;
		to_read += rest;
	}
	/* Pages the read emptied go back: an empty pipe holds none. */
	dropped = pipe_drop_pages(pipe, start, to_read);
	writers_snapshot = (uint32_t)pipe->writers;
	count_snapshot = pipe->count;
	ir0_spin_unlock_irqrestore(&pipe_lock, irq_flags);
	pipe_free_pages(dropped);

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
	size_t pos;

	if (!pipe || (!buf && count > 0))
		return -EINVAL;

	src = (const char *)buf;
	/*
	 * Prepend in order. A writer may have reused the space this read
	 * freed; restore only what still fits. The caller still reports
	 * -EFAULT, so userspace retries the bytes that did not fit.
	 */
	for (;;)
	{
		int ret;

		irq_flags = ir0_spin_lock_irqsave(&pipe_lock);
		space = pipe_room(pipe);
		n = (count < space) ? count : space;
		pos = (pipe->read_pos + pipe->size - n) % pipe->size;
		ret = pipe_need_pages(pipe, pos, n, &irq_flags);
		if (ret == 0)
			break;
		if (ret < 0)
			return 0;
	}
	pipe->read_pos = pos;
	pipe_ring_put(pipe, &pos, src, n);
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

int pipe_write(pipe_t *pipe, const void *buf, size_t count, size_t total)
{
	if (!pipe || !buf)
		return -EINVAL;

	/* Same critical section as pipe_read: see the comment there. */
	unsigned long irq_flags;
	size_t space;
	size_t to_write;
	const char *src = (const char *)buf;
	size_t bytes_written;
	uint32_t readers_snapshot;
	uint32_t writers_snapshot;
	size_t count_snapshot;
	int ret;

	for (;;)
	{
		irq_flags = ir0_spin_lock_irqsave(&pipe_lock);
		if (pipe->readers <= 0)
		{
			readers_snapshot = (uint32_t)pipe->readers;
			writers_snapshot = (uint32_t)pipe->writers;
			count_snapshot = pipe->count;
			ir0_spin_unlock_irqrestore(&pipe_lock, irq_flags);

			ktm_event_emit4(KTM_EVENT_PIPE_EPIPE, KTM_SUBSYS_IPC,
					pipe->pipe_id,
					(uint64_t)readers_snapshot,
					(uint64_t)writers_snapshot,
					(uint64_t)count_snapshot);
			return -EPIPE;
		}

		space = pipe_room(pipe);
		/*
		 * Linux pipe(7): a write(2) of at most PIPE_BUF bytes is atomic.
		 * If it does not fit whole, queue nothing: blocking callers
		 * wait and O_NONBLOCK sees EAGAIN. A larger write may queue
		 * any part, so it only waits for a full pipe.
		 */
		if (space == 0 || (total <= (size_t)PIPE_BUF && space < count))
		{
			ir0_spin_unlock_irqrestore(&pipe_lock, irq_flags);
			return -EAGAIN;
		}

		to_write = (count < space) ? count : space;
		/* A packet holds at most one slot; longer writes become several. */
		if (pipe->packet && to_write > PIPE_SLOT_SIZE)
			to_write = PIPE_SLOT_SIZE;

		ret = pipe_need_pages(pipe, pipe->write_pos, to_write, &irq_flags);
		if (ret == 0)
			break;
		if (ret < 0)
			return ret;
	}

	pipe_ring_put(pipe, &pipe->write_pos, src, to_write);
	bytes_written = to_write;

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
 * pipe_move_pages - With pipe_lock held, hand the queued bytes of @pipe to
 * @pages, a ring of @size bytes that holds them (Linux pipe_resize_ring()):
 * their pages move without a copy, the bytes keep their page offset, and
 * the first queued byte lands in slot 0. A last page that would share a
 * slot with the first one has its bytes copied: into the first page when
 * the new ring wraps, else into @spare (*@spare is cleared if taken).
 * Returns the pages no queued byte uses, chained as pipe_drop_pages().
 */
static char *pipe_move_pages(pipe_t *pipe, char **pages, size_t size,
			     char **spare)
{
	size_t old_nr = pipe_slots(pipe->size);
	size_t nr = pipe_slots(size);
	size_t off = pipe->read_pos % PIPE_SLOT_SIZE;
	size_t head = pipe->read_pos / PIPE_SLOT_SIZE;
	size_t span = pipe->count ? (off + pipe->count + PIPE_SLOT_SIZE - 1) /
				    PIPE_SLOT_SIZE : 0;
	char *list = NULL;
	size_t j;

	for (j = 0; j < span; j++)
	{
		size_t from = (head + j) % old_nr;
		size_t to = j % nr;
		size_t tail = off + pipe->count - j * PIPE_SLOT_SIZE;

		if (j > 0 && j == span - 1 && (from == head || to == 0))
		{
			/* The first page already moved to pages[0]. */
			char *src = from == head ? pages[0] : pipe->pages[from];

			if (to == 0)
			{
				/* Wraps onto the first page: tail <= off. */
				if (src != pages[0])
					memcpy(pages[0], src, tail);
			}
			else
			{
				memcpy(*spare, src, tail);
				pages[to] = *spare;
				*spare = NULL;
			}
			continue;
		}
		pages[to] = pipe->pages[from];
		pipe->pages[from] = NULL;
	}
	for (j = 0; j < old_nr; j++)
	{
		char *page = pipe->pages[j];

		if (!page)
			continue;
		pipe->pages[j] = NULL;
		*(char **)page = list;
		list = page;
	}
	pipe->read_pos = off % size;
	pipe->write_pos = (off + pipe->count) % size;
	return list;
}

/*
 * pipe_set_size - Linux pipe_set_size(): @size rounds up to a power of two
 * of at least one slot. Growing past pipe-max-size, or past the user's
 * pipe-user-pages-soft/hard, needs privilege (EPERM); a size that cannot
 * hold what is queued is EBUSY.
 */
long pipe_set_size(pipe_t *pipe, unsigned long size)
{
	int unprivileged = pipe_is_unprivileged_user();
	unsigned long irq_flags;
	size_t new_size = PIPE_SLOT_SIZE;
	unsigned long nr_slots;
	unsigned long user_bufs;
	char **pages;
	char **old_pages;
	char *spare;
	char *list;
	uint32_t *pkt = NULL;
	uint32_t *old_pkt = NULL;
	long err = 0;
	size_t i;

	if (!pipe)
		return -EINVAL;
	if (size > (1UL << 31))
		return -EINVAL;
	while (new_size < size)
		new_size <<= 1;
	nr_slots = new_size / PIPE_SLOT_SIZE;
	/* Checked again under the lock; this spares a large allocation. */
	if (nr_slots > pipe_slots(pipe->size) && new_size > pipe_max_size &&
	    unprivileged)
		return -EPERM;

	pages = kcalloc(nr_slots, sizeof(char *));
	spare = kmalloc(PIPE_SLOT_SIZE);
	if (pipe->packet)
		pkt = kmalloc(nr_slots * sizeof(uint32_t));
	if (!pages || !spare || (pipe->packet && !pkt))
	{
		kfree(pkt);
		kfree(spare);
		kfree(pages);
		return -ENOMEM;
	}

	irq_flags = ir0_spin_lock_irqsave(&pipe_lock);
	if (nr_slots > pipe_slots(pipe->size) && new_size > pipe_max_size &&
	    unprivileged)
	{
		ir0_spin_unlock_irqrestore(&pipe_lock, irq_flags);
		kfree(pkt);
		kfree(spare);
		kfree(pages);
		return -EPERM;
	}
	user_bufs = account_pipe_buffers(pipe->user, pipe->nr_accounted,
					 nr_slots);
	if (nr_slots > pipe->nr_accounted &&
	    (too_many_pipe_buffers_hard(user_bufs) ||
	     too_many_pipe_buffers_soft(user_bufs)) && unprivileged)
		err = -EPERM;
	else if (pipe->count > new_size ||
		 (pipe->packet && pipe->pkt_count > nr_slots))
		err = -EBUSY;
	if (err)
	{
		account_pipe_buffers(pipe->user, nr_slots, pipe->nr_accounted);
		ir0_spin_unlock_irqrestore(&pipe_lock, irq_flags);
		kfree(pkt);
		kfree(spare);
		kfree(pages);
		return err;
	}
	for (i = 0; pkt && i < pipe->pkt_count; i++)
		pkt[i] = pipe->pkt_len[(pipe->pkt_head + i) %
				       pipe_slots(pipe->size)];
	list = pipe_move_pages(pipe, pages, new_size, &spare);
	old_pages = pipe->pages;
	pipe->pages = pages;
	pipe->size = new_size;
	pipe->nr_accounted = nr_slots;
	if (pkt)
	{
		old_pkt = pipe->pkt_len;
		pipe->pkt_len = pkt;
		pipe->pkt_head = 0;
	}
	ir0_spin_unlock_irqrestore(&pipe_lock, irq_flags);
	pipe_free_pages(list);
	kfree(old_pages);
	kfree(old_pkt);
	kfree(spare);
	return (long)new_size;
}
