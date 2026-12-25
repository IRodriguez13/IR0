/**
 * IR0 Kernel — Core system software
 *
 * This file is part of the IR0 Operating System.
 * Distributed under the terms of the GNU General Public License v3.0.
 * See the LICENSE file in the project root for full license information.
 *
 * File: files_struct.h
 * Description: Descriptor tables, private to a process or shared by threads.
 *
 * Ownership:
 *   - files_create() returns refcount=1
 *   - files_get() / files_put() balance shares (CLONE_FILES)
 *   - the last files_put() closes every descriptor, and may sleep
 */

/* SPDX-License-Identifier: GPL-3.0-only */

#pragma once

#include <ir0/fd_types.h>
#include <ir0/file.h>
#include <ir0/refcount.h>
#include <ir0/spinlock.h>
#include <stdint.h>

struct process;

/* Live object cookie; files_put poisons to IR0_FILES_MAGIC_DEAD before free. */
#define IR0_FILES_MAGIC		0x46494C45u /* 'FILE' */
#define IR0_FILES_MAGIC_DEAD	0xDEADF11Eu

typedef struct files_struct
{
	uint32_t magic;
	refcount_t refcount;
	ir0_spinlock_t lock; /* the table (Linux files->file_lock) */
	int max_fds; /* allocated slots; grows up to RLIMIT_NOFILE */
	fd_entry_t *fd_table;
} files_struct_t;

/*
 * True if @f is a live kernel files_struct. Rejects NULL, non-heap pointers
 * (garbage like 0x220000000b), bad magic, and dead refcount before any
 * fd_table[] load. IR0 kmalloc uses identity heap — do not use access_ok().
 */
int files_struct_live(const files_struct_t *f);

files_struct_t *files_create(void);
files_struct_t *files_get(files_struct_t *f);
void files_put(files_struct_t *f);

void process_files_bind(struct process *p, files_struct_t *f);
/* Drop @p's reference to its table (Linux exit_files()). */
void exit_files(struct process *p);

/*
 * The F_SETOWN owner of an O_ASYNC descriptor of @p open on device
 * @device_id, or 0. Callable from an interrupt, with the registry lock held
 * so that @p stays.
 */
int32_t files_async_owner(struct process *p, uint32_t device_id);

/* The first open descriptor of @f that is >= @from, or -1. */
int files_next_fd(files_struct_t *f, int from);
/* FD_CLOEXEC of @fd in @f (Linux close_on_exec()): 0, 1 or -EBADF. */
int files_fd_cloexec(files_struct_t *f, int fd);

/* How many descriptors of @p are open, and how many name a pipe. */
void files_count(struct process *p, uint64_t *open, uint64_t *pipes);

/*
 * Grow @f so slot indexes [0, min_span) exist. @limit is the task's
 * RLIMIT_NOFILE (already capped). Returns 0, -EMFILE or -ENOMEM.
 */
int files_grow(files_struct_t *f, int min_span, int limit);

/* CLONE_FILES: share parent's table (same memory). Returns 0 or -errno. */
int process_files_share(struct process *child, struct process *parent);

/* fork: duplicate table into child's private files_struct. Returns 0 or -errno. */
int process_files_clone(struct process *child, struct process *parent);

/*
 * Give @p a table of its own when another task shares it (Linux
 * unshare_files()). Returns 0 or -errno.
 */
int unshare_files(struct process *p);

/* execve(2): close the FD_CLOEXEC descriptors of @f. */
void do_close_on_exec(files_struct_t *f);

/* close(2) of one descriptor of @f. Returns 0 or -EBADF. */
int files_close_fd(files_struct_t *f, int fd);
