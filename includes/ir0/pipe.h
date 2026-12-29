/* SPDX-License-Identifier: GPL-3.0-only */
/**
 * IR0 Kernel — Core system software
 * Copyright (C) 2025  Iván Rodriguez
 *
 * File: pipe.h
 * Description: Basic IPC pipes implementation
 */

#ifndef _IR0_PIPE_H
#define _IR0_PIPE_H

#include <stdint.h>
#include <ir0/wait.h>
#include <stddef.h>

struct inode;

/*
 * Linux pipe_buffer slot, one page: a pipe of N bytes has N / PIPE_SLOT_SIZE
 * of them, each backed by a page allocated on first write and freed once
 * read, so an empty pipe holds no page. A packet (pipe2(O_DIRECT)) takes
 * one slot.
 */
#define PIPE_SLOT_SIZE 4096
/* Slots of a new pipe (Linux PIPE_DEF_BUFFERS): 64 KiB. */
#define PIPE_DEF_BUFFERS 16
/* Slots of a new pipe once its user passed pipe-user-pages-soft. */
#define PIPE_MIN_DEF_BUFFERS 2
/* Capacity of a new pipe; F_SETPIPE_SZ resizes it (fcntl(2)). */
#define PIPE_SIZE (PIPE_DEF_BUFFERS * PIPE_SLOT_SIZE)
/* POSIX atomic write guarantee (Linux pipe(7)): one page. */
#define PIPE_BUF  4096
/* Default /proc/sys/fs/pipe-max-size. */
#define PIPE_MAX_SIZE 1048576

/*
 * Linux sysctls (pipe(7)): the largest F_SETPIPE_SZ without privilege,
 * and the pages a user's pipes may hold before new pipes shrink to
 * PIPE_MIN_DEF_BUFFERS (soft) or fail (hard); 0 is no limit. Root is
 * exempt from all three.
 */
extern unsigned int pipe_max_size;
extern unsigned long pipe_user_pages_soft;
extern unsigned long pipe_user_pages_hard;

typedef struct pipe
{
	/* size / PIPE_SLOT_SIZE pages, NULL while no queued byte uses one. */
	char **pages;
	/* Capacity in bytes: a power of two of at least one slot. */
	size_t size;
	/* The creating user's uid (Linux pipe->user), the slots charged to it. */
	uint32_t user;
	unsigned long nr_accounted;
	size_t read_pos;
	size_t write_pos;
	size_t count;
	uint64_t pipe_id;	/* its inode number when it has no FIFO inode */
	int fd_refs;
	/* An open in progress pins the object until pipe_wait_leave(). */
	int wait_refs;
	wait_queue_head_t rd_wait;
	wait_queue_head_t wr_wait;
	int readers;
	int writers;
	int closed_read;
	int closed_write;
	/*
	 * The FIFO inode this pipe belongs to (Linux inode->i_pipe), with a
	 * reference, or NULL for pipe(2). A FIFO pipe lives while any end is
	 * open; the last close detaches it from the inode and frees it.
	 */
	struct inode *inode;
	/* Ends ever opened (Linux r_counter/w_counter): a FIFO opener waits
	 * for a partner that may have come and gone already. */
	unsigned int r_counter;
	unsigned int w_counter;
	/*
	 * Packet mode (pipe2(O_DIRECT)): each write is a packet and a read
	 * returns at most one, dropping what it leaves (Linux
	 * PIPE_BUF_FLAG_PACKET). pkt_len[] is a ring of queued packet sizes.
	 */
	int packet;
	uint32_t *pkt_len;
	unsigned int pkt_head;
	unsigned int pkt_count;
} pipe_t;

/* Packets a pipe of @size bytes holds (its pipe_buffer slots). */
static inline unsigned int pipe_slots(size_t size)
{
	return (unsigned int)(size / PIPE_SLOT_SIZE);
}

/* Bytes a write may queue now: none once packet mode has no free slot. */
static inline size_t pipe_room(const pipe_t *pipe)
{
	if (pipe->packet && pipe->pkt_count >= pipe_slots(pipe->size))
		return 0;
	return pipe->size - pipe->count;
}

/*
 * A new pipe charged to the caller's user (Linux alloc_pipe_info()), or
 * NULL when out of memory or past pipe-user-pages-hard.
 */
pipe_t *pipe_create(void);
/* Make @pipe packet-mode (pipe2(O_DIRECT)) before either end is used. */
int pipe_set_packet(pipe_t *pipe);
/* F_SETPIPE_SZ: round @size up and resize; the new size or -errno. */
long pipe_set_size(pipe_t *pipe, unsigned long size);
int pipe_read(pipe_t *pipe, void *buf, size_t count);
/*
 * Queue up to @count bytes of a write(2) of @total bytes: a @total of at
 * most PIPE_BUF is atomic (all of @count or -EAGAIN), a larger one may
 * queue part. Returns the bytes queued or -errno.
 */
int pipe_write(pipe_t *pipe, const void *buf, size_t count, size_t total);
/* Put bytes back at the read end. Returns how many fit. */
int pipe_unread(pipe_t *pipe, const void *buf, size_t count);
void pipe_close_end(pipe_t *pipe, int end);
/* Wake the readers, the writers and the pollers of @pipe to look again. */
void pipe_wake_all(pipe_t *pipe);
void pipe_wait_enter(pipe_t *pipe);
void pipe_wait_leave(pipe_t *pipe);
void pipe_acquire_end(pipe_t *pipe, int end);
int pipe_named_peer_is_open(pipe_t *pipe, int end);
/* Opens so far of the end that partners @end (Linux wait_for_partner()). */
unsigned int pipe_partner_count(pipe_t *pipe, int end);
/*
 * Sleep until the partner of @end opens after the @seen opens it had: one that
 * closed since counts too. -ERESTARTSYS for a signal.
 */
int pipe_wait_for_partner(pipe_t *pipe, int end, unsigned int seen);
/*
 * The pipe of FIFO @inode (Linux fifo_open()), made at the first open,
 * pinned for the caller until pipe_wait_leave() once it holds its end.
 */
pipe_t *pipe_fifo_get(struct inode *inode);

void pipe_stats_get(uint64_t *created, uint64_t *destroyed);
void pipe_ktm_note_read_sleep(pipe_t *pipe);
void pipe_ktm_note_read_wake(pipe_t *pipe);
void pipe_ktm_note_write_wake(pipe_t *pipe);
void pipe_abort_unopened(pipe_t *pipe);

#endif /* _IR0_PIPE_H */
