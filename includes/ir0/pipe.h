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
#include <stddef.h>

struct inode;

/* Capacity of a new pipe; F_SETPIPE_SZ resizes it (fcntl(2)). */
#define PIPE_SIZE 4096
/* POSIX atomic write guarantee (Linux pipe(7)): one page. */
#define PIPE_BUF  4096
/*
 * Linux pipe_buffer slot: a packet (pipe2(O_DIRECT)) takes one slot, and a
 * pipe of N bytes has N / PIPE_SLOT_SIZE of them.
 */
#define PIPE_SLOT_SIZE 4096
/* Largest F_SETPIPE_SZ without privilege (/proc/sys/fs/pipe-max-size). */
#define PIPE_MAX_SIZE 1048576

typedef struct pipe
{
	char *buffer;
	/* Capacity in bytes: a power of two, PIPE_SIZE..PIPE_MAX_SIZE. */
	size_t size;
	size_t read_pos;
	size_t write_pos;
	size_t count;
	uint64_t pipe_id;
	int fd_refs;
	/* Blocked read/write syscalls pin the object until pipe_wait_leave(). */
	int wait_refs;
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

pipe_t *pipe_create(void);
/* Make @pipe packet-mode (pipe2(O_DIRECT)) before either end is used. */
int pipe_set_packet(pipe_t *pipe);
/* F_SETPIPE_SZ: round @size up and resize; the new size or -errno. */
long pipe_set_size(pipe_t *pipe, unsigned long size, int privileged);
int pipe_read(pipe_t *pipe, void *buf, size_t count);
int pipe_write(pipe_t *pipe, const void *buf, size_t count);
/* Put bytes back at the read end. Returns how many fit. */
int pipe_unread(pipe_t *pipe, const void *buf, size_t count);
void pipe_close_end(pipe_t *pipe, int end);
void pipe_wait_enter(pipe_t *pipe);
void pipe_wait_leave(pipe_t *pipe);
void pipe_acquire_end(pipe_t *pipe, int end);
int pipe_named_peer_is_open(pipe_t *pipe, int end);
/* Opens so far of the end that partners @end (Linux wait_for_partner()). */
unsigned int pipe_partner_count(pipe_t *pipe, int end);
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
