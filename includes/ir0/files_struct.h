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

#include <ir0/bitops.h>
#include <ir0/file.h>
#include <ir0/rcupdate.h>
#include <ir0/refcount.h>
#include <ir0/spinlock.h>
#include <stdint.h>

struct process;

/* Live object cookie; files_put poisons to IR0_FILES_MAGIC_DEAD before free. */
#define IR0_FILES_MAGIC		0x46494C45u /* 'FILE' */
#define IR0_FILES_MAGIC_DEAD	0xDEADF11Eu

/* RLIMIT_NOFILE of a task that nobody gave another (Linux <linux/fs.h>). */
#define INR_OPEN_CUR	1024
#define INR_OPEN_MAX	4096

/*
 * /proc/sys/fs/nr_open: no table grows past it, nor any RLIMIT_NOFILE. Linux
 * default and bounds; a table is a whole number of longs of bits.
 */
extern unsigned int sysctl_nr_open;
#define NR_OPEN_MIN	((unsigned int)BITS_PER_LONG)
#define NR_OPEN_MAX	((unsigned int)(INT32_MAX / sizeof(void *)) & -NR_OPEN_MIN)

/*
 * The slots of a table (Linux struct fdtable). One allocation, replaced whole
 * to grow: fget() follows files->fdt and fd[] under RCU, everything else holds
 * files->lock. All state of the open file lives in struct file, which dup(2)
 * and fork(2) share; only close-on-exec belongs to the descriptor. One that is
 * in open_fds with no file is reserved: get_unused_fd_flags() to fd_install().
 */
struct fdtable
{
	struct rcu_head rcu;
	unsigned int max_fds;		/* a multiple of BITS_PER_LONG */
	struct file **fd;		/* one reference each */
	unsigned long *open_fds;
	unsigned long *close_on_exec;
	unsigned long *full_fds_bits;	/* the words of open_fds without a zero */
};

typedef struct files_struct
{
	uint32_t magic;
	refcount_t refcount;
	ir0_spinlock_t lock; /* the table (Linux files->file_lock) */
	unsigned int next_fd; /* none is free below it */
	struct fdtable *fdt;
} files_struct_t;

/*
 * True if @f is a live kernel files_struct. Rejects NULL, non-heap pointers
 * (garbage like 0x220000000b), bad magic, and dead refcount before any
 * load of the table. IR0 kmalloc uses identity heap — do not use access_ok().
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

/* The slots that the table of @f has now. */
unsigned int files_max_fds(files_struct_t *f);

/* With the lock of the table: @fd is taken. */
static inline void fdtable_set_open(struct fdtable *fdt, unsigned int fd)
{
	unsigned int word = fd / BITS_PER_LONG;

	__set_bit(fd, fdt->open_fds);
	if (!~fdt->open_fds[word])
		__set_bit(word, fdt->full_fds_bits);
}

/* The first open descriptor of @f that is >= @from, or -1. */
int files_next_fd(files_struct_t *f, int from);
/* FD_CLOEXEC of @fd in @f (Linux close_on_exec()): 0, 1 or -EBADF. */
int files_fd_cloexec(files_struct_t *f, int fd);

/* How many descriptors of @p are open, and how many name a pipe. */
void files_count(struct process *p, uint64_t *open, uint64_t *pipes);

/*
 * Make room for descriptor @fd in @f (Linux expand_files()): 0, -ENOMEM, or
 * -EMFILE past sysctl_nr_open. The RLIMIT_NOFILE is the caller's to look at.
 * May sleep.
 */
int expand_files(files_struct_t *f, unsigned int fd);

/*
 * The table of a new task (Linux copy_files()): @parent's own with CLONE_FILES
 * in @clone_flags, else one that names the same open files. 0 or -errno.
 */
int copy_files(unsigned long clone_flags, struct process *child,
	       struct process *parent);

/*
 * Give @p a table of its own when another task shares it (Linux
 * unshare_files()). Returns 0 or -errno.
 */
int unshare_files(struct process *p);

/* execve(2): close the FD_CLOEXEC descriptors of @f. */
void do_close_on_exec(files_struct_t *f);

/* close(2) of one descriptor of @f. Returns 0 or -EBADF. */
int files_close_fd(files_struct_t *f, int fd);
