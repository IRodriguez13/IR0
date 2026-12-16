/* SPDX-License-Identifier: GPL-3.0-only */
/**
 * IR0 Kernel — Core system software
 * Copyright (C) 2026  Iván Rodriguez
 *
 * File: shmem.h
 * Description: Memory that files name and mappings share (Linux mm/shmem.c).
 */

#pragma once

#include <stdint.h>

struct file;
struct mmap_region;
struct vm_operations;

/* The largest object (Linux MAX_LFS_FILESIZE). */
#define SHMEM_MAX_SIZE ((uint64_t)INT64_MAX & ~(uint64_t)0xfff)

/*
 * A new object of @size bytes, all zeros, open O_RDWR with @flags more, that
 * /proc names @name. NULL without memory. It lives as long as the file.
 */
struct file *shmem_file_setup(const char *name, uint64_t size, int flags);
uint64_t shmem_size(const struct file *f);
/* Pages that take memory; a hole takes none. */
uint64_t shmem_resident_pages(struct file *f);
int shmem_truncate(struct file *f, uint64_t length);
/* Back @vma, shared anonymous memory, with an object of its own. */
int shmem_zero_setup(struct mmap_region *vma);

/* What its mappings do; ipc/sysv_shm.c adds its own accounting. */
extern const struct vm_operations shmem_vm_ops;
