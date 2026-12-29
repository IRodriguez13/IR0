/**
 * IR0 Kernel — Core system software
 * Copyright (C) 2026  Iván Rodriguez
 *
 * File: dma-buf.c
 * Description: dma-buf files (Linux drivers/dma-buf/dma-buf.c): a buffer
 *              of one driver offered to processes and other drivers as a
 *              file descriptor. The file is the buffer's lifetime.
 */

/* SPDX-License-Identifier: GPL-3.0-only */

#include <ir0/dma-buf.h>
#include <ir0/copy_user.h>
#include <ir0/err.h>
#include <ir0/errno.h>
#include <ir0/fcntl.h>
#include <ir0/file.h>
#include <ir0/kmem.h>
#include <ir0/page.h>
#include <ir0/vma.h>
#include <linux/dma-buf.h>
#include <string.h>

static void dma_buf_release(struct file *f)
{
	struct dma_buf *dmabuf = f->private_data;

	dmabuf->ops->release(dmabuf);
	kfree(dmabuf);
}

static int dma_buf_mmap(struct file *f, struct mmap_region *vma)
{
	struct dma_buf *dmabuf = f->private_data;
	uint64_t pages = (dmabuf->size + PAGE_SIZE_4KB - 1) / PAGE_SIZE_4KB;

	if (!dmabuf->ops->mmap)
		return -EINVAL;
	if (vma->pgoff > pages || vma->length / PAGE_SIZE_4KB > pages - vma->pgoff)
		return -EINVAL;
	return dmabuf->ops->mmap(dmabuf, vma);
}

/* Only the size is there to find: SEEK_END 0, or back to 0 (Linux dma_buf_llseek()). */
static int64_t dma_buf_llseek(struct file *f, off_t offset, int whence)
{
	struct dma_buf *dmabuf = f->private_data;

	if (offset != 0 || (whence != SEEK_SET && whence != SEEK_END))
		return -EINVAL;
	return whence == SEEK_END ? (int64_t)dmabuf->size : 0;
}

static int64_t dma_buf_ioctl(struct file *f, uint32_t request, void *arg)
{
	struct dma_buf *dmabuf = f->private_data;
	struct dma_buf_sync sync;
	unsigned int dir;

	if (request != DMA_BUF_IOCTL_SYNC)
		return -ENOTTY;
	if (copy_from_user(&sync, arg, sizeof(sync)))
		return -EFAULT;
	if (sync.flags & ~DMA_BUF_SYNC_VALID_FLAGS_MASK || !(sync.flags & DMA_BUF_SYNC_RW))
		return -EINVAL;
	dir = (unsigned int)(sync.flags & DMA_BUF_SYNC_RW);
	if (sync.flags & DMA_BUF_SYNC_END)
		return dmabuf->ops->end_cpu_access ? dmabuf->ops->end_cpu_access(dmabuf, dir) : 0;
	return dmabuf->ops->begin_cpu_access ? dmabuf->ops->begin_cpu_access(dmabuf, dir) : 0;
}

static int dma_buf_dname(struct file *f, char *buf, size_t count)
{
	(void)f;
	if (count < sizeof("/dmabuf:"))
		return -ENAMETOOLONG;
	memcpy(buf, "/dmabuf:", sizeof("/dmabuf:"));
	return (int)(sizeof("/dmabuf:") - 1);
}

static const struct file_operations dma_buf_fops = {
	.type = FILE_DMABUF,
	.name = "dmabuf",
	.mmap = dma_buf_mmap,
	.llseek = dma_buf_llseek,
	.ioctl = dma_buf_ioctl,
	.dname = dma_buf_dname,
	.release = dma_buf_release,
};

struct dma_buf *dma_buf_export(const struct dma_buf_ops *ops, void *priv, size_t size,
			       int flags)
{
	struct dma_buf *dmabuf;

	if (!ops || !ops->release || !size)
		return NULL;
	dmabuf = kcalloc(1, sizeof(*dmabuf));
	if (!dmabuf)
		return NULL;
	dmabuf->size = size;
	dmabuf->ops = ops;
	dmabuf->priv = priv;
	dmabuf->file = file_alloc(&dma_buf_fops, dmabuf, flags & O_ACCMODE, NULL);
	if (IS_ERR(dmabuf->file))
	{
		kfree(dmabuf);
		return NULL;
	}
	return dmabuf;
}

int dma_buf_fd(struct dma_buf *dmabuf, int flags)
{
	if (!dmabuf || (flags & ~O_CLOEXEC))
		return -EINVAL;
	return fd_install_file(dmabuf->file, flags);
}

int dma_buf_get(int fd, struct dma_buf **out)
{
	struct file *f = fget(fd);

	if (!f)
		return -EBADF;
	if (!file_is(f, FILE_DMABUF))
	{
		fput(f);
		return -EINVAL;
	}
	*out = f->private_data;
	return 0;
}

void get_dma_buf(struct dma_buf *dmabuf)
{
	(void)get_file(dmabuf->file);
}

void dma_buf_put(struct dma_buf *dmabuf)
{
	if (dmabuf)
		fput(dmabuf->file);
}
