/* SPDX-License-Identifier: GPL-3.0-only */
/**
 * IR0 Kernel — Core system software
 * Copyright (C) 2026  Iván Rodriguez
 *
 * File: file.c
 * Description: tmpfs: the contents of a file.
 */

#include "tmpfs_internal.h"
#include <ir0/file.h>
#include <ir0/vfs_file.h>

int tmpfs_file_read(tmpfs_file_t *file, void *buf, size_t count,
                           size_t *read_count, off_t offset)
{
    size_t pos;
    size_t to_read;
    size_t done = 0;

    if (read_count)
        *read_count = 0;
    if (!buf || offset < 0)
        return -EINVAL;

    pos = (size_t)offset;
    if (pos >= file->data.size)
        return 0;  /* EOF */
    to_read = file->data.size - pos;
    if (count < to_read)
        to_read = count;

    while (done < to_read)
    {
        size_t idx = (pos + done) / TMPFS_PAGE;
        size_t in_page = (pos + done) % TMPFS_PAGE;
        size_t chunk = TMPFS_PAGE - in_page;
        uintptr_t phys;
        int ret;

        if (chunk > to_read - done)
            chunk = to_read - done;
        ret = shmem_pages_get(&file->data, idx, 0, GFP_NOFS, &phys);
        if (ret != 0)
            return ret;
        if (phys)
        {
            memcpy((uint8_t *)buf + done,
                   (const uint8_t *)phys_to_virt(phys) + in_page, chunk);
            pmm_frame_put(phys);
        }
        else
            memset((uint8_t *)buf + done, 0, chunk);
        done += chunk;
    }
    
    /* Linux relatime: the first read after a change, not every one. */
    if (done && file->times.atime <= file->times.mtime)
        file->times.atime = clock_get_current_time();
    if (read_count)
        *read_count = done;
    
    return 0;
}

static void tmpfs_grow(tmpfs_file_t *file, uint64_t end)
{
    mutex_lock(&file->data.lock);
    if (end > file->data.size)
        file->data.size = end;
    mutex_unlock(&file->data.lock);
}

int tmpfs_file_write(tmpfs_file_t *file, const void *buf, size_t count,
                            size_t *written_count, off_t offset)
{
    size_t pos;
    size_t done = 0;

    if (written_count)
        *written_count = 0;
    if (!buf || offset < 0)
        return -EINVAL;

    if (count == 0)
        return 0;

    pos = (size_t)offset;
    if (pos > SHMEM_MAX_SIZE || count > SHMEM_MAX_SIZE - pos)
        return -EFBIG;

    /* Linux generic_perform_write: a short write stops at the first error. */
    while (done < count)
    {
        size_t idx = (pos + done) / TMPFS_PAGE;
        size_t in_page = (pos + done) % TMPFS_PAGE;
        size_t chunk = TMPFS_PAGE - in_page;
        uintptr_t phys;
        int ret;

        if (chunk > count - done)
            chunk = count - done;
        /* i_data_sem is held: reclaim may not come back into a filesystem. */
        ret = shmem_pages_get(&file->data, idx, SHMEM_MAKE, GFP_NOFS, &phys);
        if (ret != 0)
        {
            if (done == 0)
                return ret;
            break;
        }
        memcpy((uint8_t *)phys_to_virt(phys) + in_page,
               (const uint8_t *)buf + done, chunk);
        pmm_frame_put(phys);
        done += chunk;
    }

    tmpfs_grow(file, pos + done);
    tmpfs_times_modified(&file->times);
    if (written_count)
        *written_count = done;
    
    return 0;
}

/*
 * Set a regular file's length (Linux shmem_setattr()). A longer file reads
 * zeros past the old end without allocating; a shorter one frees whole pages
 * past the new end and zeroes the rest of the last page, so growing it again
 * shows zeros.
 */
int tmpfs_file_truncate(tmpfs_file_t *file, size_t length)
{
    int ret;

    mutex_lock(&file->data.lock);
    ret = shmem_pages_resize(&file->data, length);
    mutex_unlock(&file->data.lock);
    if (ret == 0)
        tmpfs_times_modified(&file->times);
    return ret;
}

/* inode_io_operations: a file, named or not. */
int tmpfs_iread(struct inode *inode, void *buf, size_t count, size_t *done,
                       off_t offset)
{
    tmpfs_file_t *file = tmpfs_file_of(inode);

    if (!file)
        return -ENOENT;
    return tmpfs_file_read(file, buf, count, done, offset);
}

int tmpfs_iwrite(struct inode *inode, const void *buf, size_t count,
                        size_t *done, off_t offset)
{
    tmpfs_file_t *file = tmpfs_file_of(inode);

    if (!file)
        return -ENOENT;
    return tmpfs_file_write(file, buf, count, done, offset);
}

int tmpfs_itruncate(struct inode *inode, size_t length)
{
    tmpfs_file_t *file = tmpfs_file_of(inode);

    if (!file)
        return -ENOENT;
    return tmpfs_file_truncate(file, length);
}

/*
 * Linux shmem_fallocate(): the pages of the range are allocated (ENOSPC
 * past the mount's size), and the file grows to its end unless
 * FALLOC_FL_KEEP_SIZE; a punched hole reads as zeros from then on, its
 * pages kept, so that every mapping of them sees it.
 */
int tmpfs_ifallocate(struct inode *inode, int mode, uint64_t offset,
                            uint64_t len)
{
    tmpfs_file_t *file = tmpfs_file_of(inode);
    uint64_t end = offset + len;
    int ret = 0;

    if (!file)
        return -ENOENT;
    if (mode & ~(TMPFS_FALLOC_KEEP_SIZE | TMPFS_FALLOC_PUNCH_HOLE))
        return -EOPNOTSUPP;
    if (end > SHMEM_MAX_SIZE)
        return -EFBIG;
    mutex_lock(&file->data.lock);
    if (mode & TMPFS_FALLOC_PUNCH_HOLE)
        ret = shmem_pages_zero(&file->data, offset, end);
    else if (shmem_pages_populate(&file->data, offset, end, GFP_NOFS) != 0)
        ret = -ENOSPC;
    mutex_unlock(&file->data.lock);
    if (ret == 0 && !(mode & (TMPFS_FALLOC_KEEP_SIZE | TMPFS_FALLOC_PUNCH_HOLE)))
        tmpfs_grow(file, end);
    if (ret == 0)
        tmpfs_times_modified(&file->times);
    return ret;
}

/*
 * Mappings have the pages of the file itself, as in Linux shmem_mmap(): the
 * page cache would be a second copy of each.
 */
static struct shmem_pages *tmpfs_vma_data(const struct mmap_region *vma)
{
    return &tmpfs_file_of(file_vfs(vma->file)->inode)->data;
}

static void tmpfs_vma_open(struct mmap_region *vma)
{
    atomic_add(1, &file_vfs(vma->file)->inode->i_mmapped);
}

static void tmpfs_vma_close(struct mmap_region *vma)
{
    atomic_sub(1, &file_vfs(vma->file)->inode->i_mmapped);
}

static int tmpfs_vma_fault(struct mmap_region *vma, uint64_t pgoff,
                           unsigned int flags, uintptr_t *phys)
{
    return shmem_pages_fault(tmpfs_vma_data(vma), pgoff, flags, phys);
}

static int tmpfs_vma_punch(struct mmap_region *vma, uint64_t pgoff, size_t npages)
{
    struct shmem_pages *data = tmpfs_vma_data(vma);

    int ret;

    mutex_lock(&data->lock);
    ret = shmem_pages_zero(data, pgoff * TMPFS_PAGE, (pgoff + npages) * TMPFS_PAGE);
    mutex_unlock(&data->lock);
    return ret;
}

static bool tmpfs_vma_can_unmap(struct mmap_region *vma, uint64_t pgoff,
                                uintptr_t phys)
{
    return shmem_pages_can_unmap(tmpfs_vma_data(vma), pgoff, phys);
}

static unsigned int tmpfs_vma_reclaim(struct mmap_region *vma, uint64_t pgoff,
                                      unsigned int npages)
{
    return shmem_pages_reclaim(tmpfs_vma_data(vma), pgoff, npages);
}

static const struct vm_operations tmpfs_vm_ops = {
    .open = tmpfs_vma_open,
    .close = tmpfs_vma_close,
    .fault = tmpfs_vma_fault,
    .punch = tmpfs_vma_punch,
    .can_unmap = tmpfs_vma_can_unmap,
    .reclaim = tmpfs_vma_reclaim,
    .to_swap = true,
};

static int tmpfs_immap(struct inode *inode, struct mmap_region *vma)
{
    if (!tmpfs_file_of(inode))
        return -ENOENT;
    vma->vm_ops = &tmpfs_vm_ops;
    vma->mapping = inode;
    tmpfs_vma_open(vma);
    return 0;
}

const struct inode_io_operations tmpfs_io_ops = {
    .own_locks = true,
    .read = tmpfs_iread,
    .write = tmpfs_iwrite,
    .truncate = tmpfs_itruncate,
    .fallocate = tmpfs_ifallocate,
    .mmap = tmpfs_immap,
};
