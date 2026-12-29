/* SPDX-License-Identifier: GPL-3.0-only */
/**
 * IR0 Kernel — Core system software
 * Copyright (C) 2026  Iván Rodriguez
 *
 * File: shmem.h
 * Description: Memory that files name and mappings share (Linux mm/shmem.c).
 */

#pragma once

#include <stdbool.h>
#include <stdint.h>

struct file;
struct mmap_region;
struct vm_operations;

/* The largest object (Linux MAX_LFS_FILESIZE). */
#define SHMEM_MAX_SIZE ((uint64_t)INT64_MAX & ~(uint64_t)0xfff)

/*
 * A new object of @size bytes, all zeros, open O_RDWR with @flags more, that
 * /proc names @name, or ERR_PTR() (file_alloc()). It lives as long as the file.
 */
struct file *shmem_file_setup(const char *name, uint64_t size, int flags);
uint64_t shmem_size(const struct file *f);
/* Pages that take memory or swap; a hole takes none. */
uint64_t shmem_resident_pages(struct file *f);
int shmem_truncate(struct file *f, uint64_t length);
/*
 * shmem_read_mapping_page - The frame of page @pgoff of @f, made if it was a
 * hole, with a reference the caller drops with pmm_free_frame() (Linux
 * shmem_read_mapping_page()). 0 past the end or without memory.
 */
uintptr_t shmem_read_mapping_page(struct file *f, uint64_t pgoff);
/*
 * The seals of a memfd (Linux F_SEAL_* and memfd_add_seals()). A new object
 * has F_SEAL_SEAL; shmem_init_seals() replaces them while the file is the
 * creator's alone, and F_SEAL_EXEC there drops the x bits. fcntl(2)
 * F_GET_SEALS and F_ADD_SEALS: -EINVAL for a file of another kind.
 */
int shmem_init_seals(struct file *f, unsigned int seals);
int shmem_get_seals(struct file *f);
int shmem_add_seals(struct file *f, unsigned int seals);
/* The pages of @f, an object of these, stay in memory while @on (Linux shmem_lock()). */
void shmem_set_locked(struct file *f, bool on);
/*
 * A new open file of @f's object with the open flags @flags (Linux
 * proc_fd_link() on a memfd), or ERR_PTR(): -ENXIO for another kind.
 */
struct file *shmem_file_reopen(struct file *f, int flags);
/*
 * fallocate(2) of @f (Linux shmem_fallocate()), checked already: the pages
 * of the range made, the size grown unless FALLOC_FL_KEEP_SIZE, or with
 * FALLOC_FL_PUNCH_HOLE the range zeroed. The seals hold.
 */
int shmem_fallocate(struct file *f, int mode, uint64_t offset, uint64_t len);
/* Back @vma, shared anonymous memory, with an object of its own. */
int shmem_zero_setup(struct mmap_region *vma);

/* What its mappings do; ipc/sysv_shm.c adds its own accounting. */
extern const struct vm_operations shmem_vm_ops;
