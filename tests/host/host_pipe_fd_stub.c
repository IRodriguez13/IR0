/**
 * IR0 Kernel — Core system software
 * Copyright (C) 2026  Iván Rodriguez
 *
 * This file is part of the IR0 Operating System.
 * Distributed under the terms of the GNU General Public License v3.0.
 * See the LICENSE file in the project root for full license information.
 *
 * File: host_pipe_fd_stub.c
 * Description: KTM emit stubs for host-linked pipe.c
 */

/* SPDX-License-Identifier: GPL-3.0-only */

#include <stdint.h>

void ktm_event_emit4(uint16_t type, uint16_t subsystem,
		     uint64_t a0, uint64_t a1, uint64_t a2, uint64_t a3)
{
	(void)type;
	(void)subsystem;
	(void)a0;
	(void)a1;
	(void)a2;
	(void)a3;
}

#include <stdbool.h>

bool ktm_fault_should_fail(const char *name)
{
	(void)name;
	return false;
}

/* Kernel wake lives in fs/io_sys.c; host needs a no-op for pipe_close_end. */
struct pipe;
void pipe_wake_all(struct pipe *pipe)
{
	(void)pipe;
}

/* FIFO pipes hold their inode (fs/inode.c is not host-linked). */
struct inode;

void ihold(struct inode *inode)
{
	(void)inode;
}

void iput(struct inode *inode)
{
	(void)inode;
}

/* Pipe limits charge the caller (fs/pipe.c); host tests are privileged. */
bool capable(int cap)
{
	(void)cap;
	return true;
}

/* fs/inode.c numbers pipes; the host test only needs distinct ones. */
uint32_t get_next_ino(void)
{
	static uint32_t last = 1;

	return ++last;
}

/* fs/epoll_sys.c is not host-linked: no host file is ever watched. */
struct file;

void eventpoll_release_file(struct file *f)
{
	(void)f;
}
