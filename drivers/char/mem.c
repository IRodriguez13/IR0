/* SPDX-License-Identifier: GPL-3.0-only */
/**
 * IR0 Kernel — Core system software
 * Copyright (C) 2026  Iván Rodriguez
 *
 * File: mem.c
 * Description: /dev/null, /dev/zero and /dev/full (Linux drivers/char/mem.c).
 *              None keeps state, so none takes a lock.
 */

#include <ir0/copy_user.h>
#include <ir0/errno.h>
#include <ir0/file.h>
#include <ir0/memdev.h>
#include <ir0/mman.h>
#include <ir0/paging.h>
#include <ir0/process.h>
#include <ir0/sched.h>
#include <ir0/shmem.h>
#include <ir0/signals.h>
#include <ir0/vma.h>

static int64_t read_null(struct file *f, void *buf, size_t count)
{
	(void)f;
	(void)buf;
	(void)count;
	return 0;
}

static int64_t write_null(struct file *f, const void *buf, size_t count)
{
	(void)f;
	(void)buf;
	return (int64_t)count;
}

static int64_t read_zero(struct file *f, void *buf, size_t count)
{
	size_t done = 0;

	(void)f;
	while (done < count)
	{
		size_t n = count - done;

		if (n > PAGE_SIZE_4KB)
			n = PAGE_SIZE_4KB;
		if (clear_user((uint8_t *)buf + done, n) != 0)
			return done ? (int64_t)done : -EFAULT;
		done += n;
		if (signal_pending(process_get_current()))
			break;
		cond_resched();
	}
	return (int64_t)done;
}

static int64_t write_full(struct file *f, const void *buf, size_t count)
{
	(void)f;
	(void)buf;
	(void)count;
	return -ENOSPC;
}

/* These devices have no positions: any one will do. */
static int64_t pread_null(struct file *f, void *buf, size_t count, uint64_t pos)
{
	(void)pos;
	return f->op->read(f, buf, count);
}

static int64_t pwrite_null(struct file *f, const void *buf, size_t count,
			   uint64_t pos)
{
	(void)pos;
	return f->op->write(f, buf, count);
}

static int64_t null_lseek(struct file *f, off_t offset, int whence)
{
	(void)offset;
	(void)whence;
	f->offset = 0;
	return 0;
}

const struct file_operations null_fops = {
	.type = FILE_DEVFS,
	.name = "null",
	.read = read_null,
	.write = write_null,
	.pread = pread_null,
	.pwrite = pwrite_null,
	.llseek = null_lseek,
};

/* Linux mmap_zero(): a private mapping is plain anonymous memory. */
static int mmap_zero(struct file *f, struct mmap_region *vma)
{
	(void)f;
	return (vma->flags & MAP_SHARED) ? shmem_zero_setup(vma) : 0;
}

const struct file_operations zero_fops = {
	.type = FILE_DEVFS,
	.name = "zero",
	.read = read_zero,
	.write = write_null,
	.pread = pread_null,
	.pwrite = pwrite_null,
	.mmap = mmap_zero,
	.llseek = null_lseek,
};

const struct file_operations full_fops = {
	.type = FILE_DEVFS,
	.name = "full",
	.read = read_zero,
	.write = write_full,
	.pread = pread_null,
	.pwrite = pwrite_null,
	.llseek = null_lseek,
};
