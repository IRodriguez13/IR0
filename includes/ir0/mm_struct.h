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
#include <ir0/refcount.h>
#include <ir0/types.h>

struct mmap_region;
struct process;

/* Linux AT_VECTOR_SIZE_BASE: auxv pairs mm->saved_auxv keeps. */
#define MM_SAVED_AUXV_PAIRS 24
/* PT_LOAD segments of the executable and its interpreter that are kept. */
#define MM_IMAGE_SEGS 16
#define MM_INTERP_PATH_MAX 128

/* One PT_LOAD of the running image (Linux: a file-backed VMA from exec). */
struct mm_image_seg
{
	uint64_t start;
	uint64_t end;
	uint64_t pgoff;
	uint32_t flags; /* ELF PF_R / PF_W / PF_X */
	uint32_t interp; /* 1: mapped from the interpreter, 0: the executable */
};

/*
 * What execve(2) loaded, for core dumps (Linux mm->saved_auxv and the
 * exec VMAs): the auxv handed to the program, its PT_LOAD segments and the
 * interpreter path. fork(2) copies it with the address space.
 */
struct mm_exec_image
{
	uint64_t saved_auxv[2 * MM_SAVED_AUXV_PAIRS];
	struct mm_image_seg segs[MM_IMAGE_SEGS];
	unsigned int nr_segs;
	char interp_path[MM_INTERP_PATH_MAX];
};

typedef struct mm_struct
{
	refcount_t refcount;
	struct mutex mmap_lock;
	uint64_t *page_directory;
	uint8_t owns_tables;
	struct mmap_region *mmap_list;
	uint64_t mmap_base;
	uint64_t heap_start;
	uint64_t heap_end;
	uint64_t stack_start;
	uint64_t stack_size;
	struct mm_exec_image image;
} mm_struct_t;

/* Allocate empty mm (refcount=1). Returns NULL on OOM. */
mm_struct_t *mm_create(void);

/*
 * The VMA list, the user page tables and the cursors below change and are
 * walked under mmap_lock (Linux mmap_write_lock(); there is no shared mode).
 * The page fault handler and the copies to and from user space take it, so
 * its holder must do neither. Order: the fs-op lock goes inside it.
 */
static inline void mmap_write_lock(mm_struct_t *mm)
{
	mutex_lock(&mm->mmap_lock);
}

static inline int mmap_write_trylock(mm_struct_t *mm)
{
	return mutex_trylock(&mm->mmap_lock);
}

static inline void mmap_write_unlock(mm_struct_t *mm)
{
	mutex_unlock(&mm->mmap_lock);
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
