/**
 * IR0 Kernel — Core system software
 * Copyright (C) 2026  Iván Rodriguez
 *
 * This file is part of the IR0 Operating System.
 * Distributed under the terms of the GNU General Public License v3.0.
 * See the LICENSE file in the project root for full license information.
 *
 * File: files_struct.h
 * Description: Shared open-files object (refcount) for fork / CLONE_FILES.
 *
 * Ownership:
 *   - files_create() returns refcount=1
 *   - files_get() / files_put() balance shares (CLONE_FILES)
 *   - files_put() does not close fds — caller must release entries first
 * May sleep: no.
 */

/* SPDX-License-Identifier: GPL-3.0-only */

#pragma once

#include <ir0/fd_types.h>
#include <ir0/refcount.h>
#include <stdint.h>

struct process;

/* Live object cookie; files_put poisons to IR0_FILES_MAGIC_DEAD before free. */
#define IR0_FILES_MAGIC		0x46494C45u /* 'FILE' */
#define IR0_FILES_MAGIC_DEAD	0xDEADF11Eu

typedef struct files_struct
{
	uint32_t magic;
	refcount_t refcount;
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
/* A copy of the table of @f, *@span entries, to kfree(); no references. */
fd_entry_t *files_table_dup(files_struct_t *f, int *span);
int32_t files_async_owner(struct process *p, uint32_t device_id);

/* Current task's fd table and fd-slot accounting (fs/io_sys.c). */
fd_entry_t *get_process_fd_table(void);
void fd_slot_note_created(fd_entry_t *entry);

/* Allocated slots of the current task (0 when there is none). */
int ir0_fd_span(void);

/*
 * Grow @f so slot indexes [0, min_span) exist. @limit is the task's
 * RLIMIT_NOFILE (already capped). Returns 0, -EMFILE or -ENOMEM.
 */
int files_grow(files_struct_t *f, int min_span, int limit);

/* Make @fd indexable when it is below the task rlimit. dup2 uses -EBADF. */
int files_ensure_fd(struct process *p, int fd);

/* Lowest free descriptor >= @from, growing the table. -errno on failure. */
int fd_alloc_lowest(int from);

/* CLONE_FILES: share parent's table (same memory). Returns 0 or -errno. */
int process_files_share(struct process *child, struct process *parent);

/* fork: duplicate table into child's private files_struct. Returns 0 or -errno. */
int process_files_clone(struct process *child, struct process *parent);

/* fs/fdtable.c: close every fd of @p on exit/destroy (@pipe_trace_op tags pipe traces). */
void process_release_fds(struct process *p, const char *pipe_trace_op);

/* fs/fdtable.c: copy @parent's fd entries into @child's table. Returns 0 or -errno. */
