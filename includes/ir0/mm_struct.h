/**
 * IR0 Kernel — Core system software
 * Copyright (C) 2026  Iván Rodriguez
 *
 * This file is part of the IR0 Operating System.
 * Distributed under the terms of the GNU General Public License v3.0.
 * See the LICENSE file in the project root for full license information.
 *
 * File: mm_struct.h
 * Description: Shared address-space object (refcount) for fork/CLONE_VM.
 *
 * Ownership:
 *   - mm_create() returns refcount=1
 *   - mm_get() / mm_put() balance shares (CLONE_VM)
 *   - Last mm_put() tears down page tables + VMA list when owns_tables
 *   - process_t holds only process->mm; heap/stack/mmap live in mm_struct
 * May sleep: no (destroy may free; callers must not hold IRQ-only locks).
 */

/* SPDX-License-Identifier: GPL-3.0-only */

#pragma once

#include <stdint.h>
#include <ir0/mutex.h>
#include <ir0/rbtree.h>
#include <ir0/rwsem.h>
#include <ir0/refcount.h>
#include <ir0/types.h>
#include <asm/mmu.h>

struct file;
struct mmap_region;
struct process;

/* Linux AT_VECTOR_SIZE_BASE: auxv pairs mm->saved_auxv keeps. */
#define MM_SAVED_AUXV_PAIRS 24
/*
 * Where exec put the parts of a program (Linux mm->start_code and the like),
 * for /proc/PID/stat: a program with no code is a kernel thread to
 * killall5(8), which then leaves it alive at shutdown.
 */
struct mm_layout
{
	uint64_t start_code;
	uint64_t end_code;
	uint64_t start_data;
	uint64_t end_data;
	uint64_t start_stack;	/* the first stack pointer */
	uint64_t arg_start;
	uint64_t arg_end;
	uint64_t env_start;
	uint64_t env_end;
};

typedef struct mm_struct
{
	refcount_t refcount;
	struct rw_semaphore mmap_lock;
	/*
	 * Who changes the page tables under mmap_lock held only for reading
	 * (page faults, from the CPU or copy_*_user) holds this too and
	 * checks the entry again under it (Linux page_table_lock). A mutex:
	 * a TLB shootdown may be waited for under it. Inside mmap_lock.
	 */
	struct mutex page_table_lock;
	uint64_t *page_directory;
	/*
	 * Where its user addresses end (Linux mm->task_size): lower for a
	 * 32-bit program. Bounds what is mapped, and so what is there to
	 * read or write.
	 */
	uint64_t task_size;
	uint8_t owns_tables;
	struct mmap_region *mmap_list;
	struct rb_root mm_rb;	/* the same regions, for lookups */
	uint64_t heap_start;
	uint64_t heap_end;
	uint64_t stack_start;
	uint64_t stack_size;
	struct mm_layout layout;
	struct file *exe_file; /* the program; NULL before the first exec */
	/* Bytes mapped before the largest unmap (Linux hiwater_vm). */
	uint64_t hiwater_vm;
	/* VMA_* every new mapping gets (Linux def_flags: mlockall MCL_FUTURE). */
	unsigned int def_flags;
	/* Pages at the last look of the OOM killer, for when mmap_lock is taken. */
	uint64_t oom_pages;
	/* It is being killed and lost its private pages: they read as zeros. */
	int oom_reaped;
	struct mm_context context;	/* the ISA's own (asm/mmu.h) */
	/* Its auxv, for core dumps and /proc/<pid>/auxv. */
	uint64_t saved_auxv[2 * MM_SAVED_AUXV_PAIRS];
} mm_struct_t;

/* 1 when its program is of the 32-bit ABI. */
int mm_is_compat(const mm_struct_t *mm);

/*
 * The auxv of the program, in its words and with the AT_NULL at its end, to
 * @to, which has sizeof(mm->saved_auxv) bytes. Its size; 0 without one.
 */
size_t mm_auxv(const mm_struct_t *mm, void *to);

/* Allocate empty mm (refcount=1). Returns NULL on OOM. */
mm_struct_t *mm_create(void);

/*
 * The VMA list and tree, the user page tables and the cursors below change
 * under mmap_lock held for writing (Linux mmap_write_lock()). Who only looks
 * at the regions may hold it for reading. The page fault handler and the
 * copies to and from user space take it, so its holder must do neither.
 * Order: the locks of the VFS go inside it.
 */
static inline void mmap_write_lock(mm_struct_t *mm)
{
	down_write(&mm->mmap_lock);
}

static inline int mmap_write_trylock(mm_struct_t *mm)
{
	return down_write_trylock(&mm->mmap_lock);
}

static inline void mmap_write_unlock(mm_struct_t *mm)
{
	up_write(&mm->mmap_lock);
}

static inline void mmap_read_lock(mm_struct_t *mm)
{
	down_read(&mm->mmap_lock);
}

static inline int mmap_read_trylock(mm_struct_t *mm)
{
	return down_read_trylock(&mm->mmap_lock);
}

static inline void mmap_read_unlock(mm_struct_t *mm)
{
	up_read(&mm->mmap_lock);
}

/* Bump refcount. Returns mm or NULL. */
mm_struct_t *mm_get(mm_struct_t *mm);

/* Drop refcount; destroy on zero. */
void mm_put(mm_struct_t *mm);

/* Live mm_struct users (CLONE_VM shares). */
int mm_users(const mm_struct_t *mm);

/* Initialize an empty mm with its translation root and ownership contract. */
void mm_init_root(mm_struct_t *mm, uint64_t *root, int owns_tables);

/* Attach @mm to process (sole address-space pointer on process_t). */
void process_mm_bind(struct process *p, mm_struct_t *mm);

/*
 * Allocate an mm and attach the currently active translation root to @p.
 * owns_tables=1 is honest only when a distinct kernel root is pinned so
 * process_mm_release_on_exit() can switch away before mm_put. Idempotent
 * if @p already holds the same root.
 */

/* Share parent's mm with child (CLONE_VM). Returns 0 or -errno. */
int process_mm_share(struct process *child, struct process *parent);

/*
 * Replace a shared mm with a private empty address space (Linux exec_mmap).
 * Binds and activates the new mm, then wakes a vfork parent, then mmput(old)
 * so later unmap cannot tear down the parent's tables. Returns 0 or -errno.
 */
int exec_detach_shared_mm(struct process *proc);

/*
 * Linux de_thread(): end every other thread of @self's group, wait until
 * they are gone and make @self the leader, with the pid of the process.
 * -EAGAIN when the group is exiting or another thread is in execve(2).
 */
int de_thread(struct process *self);

/* Set mmap_list head on process->mm. */
void process_mm_set_mmap_list(struct process *p, struct mmap_region *list);

/* 1 if sole owner of page tables / may free via mm_put. */
int process_mm_owns_tables(const struct process *p);

/* 1 if process has an mm object (required for user address space). */
int process_mm_ok(const struct process *p);

/* Page and table counts of one user address-space teardown. */
typedef struct
{
	uint64_t mapped_pages;
	uint64_t freed_pages;
	uint64_t missing_pages;
	uint64_t level1_present;
	uint64_t level2_present;
	uint64_t level3_present;
	uint64_t leaf_present;
	uint64_t root_freed;
	uint64_t level1_freed;
	uint64_t level2_freed;
	uint64_t level3_freed;
	uint64_t leaf_freed;
} process_reclaim_stats_t;

/* mm/process_mm.c: address-space teardown and fork copy. */
void process_unmap_user_pages_all(address_space_root_t root,
				  process_reclaim_stats_t *stats);
/* A copy of @list in @clone for fork(2), less what MADV_DONTFORK leaves out. */
int process_clone_mmap_list(const struct mmap_region *list,
			    struct mmap_region **clone);
void process_fork_destroy_child_mm(struct process *child);
