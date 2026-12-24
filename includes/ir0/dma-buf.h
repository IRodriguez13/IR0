/**
 * IR0 Kernel — Core system software
 * Copyright (C) 2026  Iván Rodriguez
 *
 * File: dma-buf.h
 * Description: Buffers shared between drivers and processes as file
 *              descriptors (Linux include/linux/dma-buf.h).
 */

/* SPDX-License-Identifier: GPL-3.0-only */

#pragma once

#include <stddef.h>

struct dma_buf;
struct file;
struct mmap_region;

/* What the exporter does (Linux struct dma_buf_ops). */
struct dma_buf_ops
{
	/* The last reference went: let go of @dmabuf->priv. */
	void (*release)(struct dma_buf *dmabuf);
	/* mmap(2) of the buffer; vma->pgoff counts from its start. */
	int (*mmap)(struct dma_buf *dmabuf, struct mmap_region *vma);
	/*
	 * The CPU starts or ends touching the buffer (DMA_BUF_IOCTL_SYNC):
	 * an exporter whose device does not snoop the CPU's caches makes them
	 * agree here. NULL: nothing to do. @dir: DMA_BUF_SYNC_READ/WRITE.
	 */
	int (*begin_cpu_access)(struct dma_buf *dmabuf, unsigned int dir);
	int (*end_cpu_access)(struct dma_buf *dmabuf, unsigned int dir);
};

struct dma_buf
{
	size_t size;
	const struct dma_buf_ops *ops;
	void *priv;			/* the exporter's */
	struct file *file;		/* holds the only reference to this */
};

/*
 * A new buffer of @size bytes over @priv (Linux dma_buf_export()), with one
 * reference on its file; NULL without memory. @flags: O_RDWR or O_RDONLY.
 */
struct dma_buf *dma_buf_export(const struct dma_buf_ops *ops, void *priv, size_t size,
			       int flags);
/* A descriptor of the caller for @dmabuf; takes over the caller's reference on success. */
int dma_buf_fd(struct dma_buf *dmabuf, int flags);
/*
 * The buffer behind the caller's @fd, referenced, in @out (Linux
 * dma_buf_get()): -EBADF for no such descriptor, -EINVAL for another file.
 */
int dma_buf_get(int fd, struct dma_buf **out);
void get_dma_buf(struct dma_buf *dmabuf);
void dma_buf_put(struct dma_buf *dmabuf);
