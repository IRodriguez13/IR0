/**
 * IR0 Kernel — Core system software
 * Copyright (C) 2026  Iván Rodriguez
 *
 * This file is part of the IR0 Operating System.
 * Distributed under the terms of the GNU General Public License v3.0.
 * See the LICENSE file in the project root for full license information.
 *
 * File: io_syscalls.h
 * Description: IR0 kernel header — io syscalls
 */

/* SPDX-License-Identifier: GPL-3.0-only */

#pragma once

#include <ir0/types.h>
#include <ir0/poll.h>
#include <ir0/select.h>
#include <ir0/time.h>
#include <ir0/process.h>
#include <ir0/pipe.h>
#include <ir0/files_struct.h>
#include <ir0/devfs.h>
#include <stddef.h>

int64_t sys_poll(struct pollfd *user_fds, unsigned int nfds, int timeout_ms);
int64_t sys_ppoll(struct pollfd *user_fds, unsigned int nfds,
		  const struct timespec *timeout, const sigset_t *sigmask,
		  size_t sigsetsize);
int64_t sys_select(int nfds, fd_set *user_r, fd_set *user_w, fd_set *user_e,
		   struct timeval *user_tv);
int64_t io_select_timeout_ms(int nfds, fd_set *user_r, fd_set *user_w,
			     fd_set *user_e, int timeout_ms, int has_timeout);
int io_temp_sigmask_begin(const void *user_sigmask, size_t sigsetsize,
			  int *applied, uint64_t *saved_mask);
void io_temp_sigmask_end(int applied, uint64_t saved_mask);
int64_t syscall_sleep_ms_locked(uint64_t ms);
/*
 * fd_poll_mask - Linux vfs_poll(): the poll(2) events @fd of @proc (NULL:
 * the caller) has now, or POLLNVAL when @fd is not open.
 */
unsigned int fd_poll_mask(process_t *proc, int fd);

/*
 * poll_wait_fds - Linux do_poll(): sleep until one of @fds has revents,
 * @expire (uptime ms, (uint64_t)-1 for none) passes or a signal arrives.
 * @epoll drops closed fds instead of reporting POLLNVAL. Returns the ready
 * count, 0 at the deadline, or -EINTR.
 */
int poll_wait_fds(struct pollfd *fds, unsigned int nfds, uint64_t expire,
                  int epoll);

/*
 * fd_wait_event - Block until @fd has one of @events (or POLLERR/POLLHUP,
 * or is closed) or @expire (uptime ms, 0 for none) passes. Returns 0 (the
 * caller retries its operation) or -ERESTARTSYS for a signal.
 */
int64_t fd_wait_event(int fd, unsigned int events, uint64_t expire);

int64_t sys_close(int fd);
int64_t sys_lseek(int fd, off_t offset, int whence);
int64_t sys_dup(int oldfd);
int64_t sys_dup2(int oldfd, int newfd);
int64_t sys_dup3(int oldfd, int newfd, int flags);
int64_t sys_ioctl(int fd, uint64_t request, void *arg);
int64_t sys_fcntl(int fd, int cmd, unsigned long arg);
int64_t sys_pipe(int pipefd[2]);
int64_t sys_pipe2(int pipefd[2], int flags);
/* Linux syslog(2) / klogctl (read the kernel log ring). */
int stdio_is_redirected(fd_entry_t *fd_table, int fd);
int pipe_wait(process_t *proc, pipe_t *pipe, int waiting_read, size_t write_need);
void pipe_wake_all(pipe_t *pipe);
void pipe_purge_waiters_for_process(process_t *proc);
