/* SPDX-License-Identifier: GPL-3.0-only */
/**
 * IR0 Kernel — Core system software
 * Copyright (C) 2026  Iván Rodriguez
 *
 * File: file.c
 * Description: tmpfs file contents
 */

#include "tmpfs_internal.h"

void tmpfs_free_pages_from(tmpfs_file_t *file, size_t first)
{
    tmpfs_data_t *tmpfs = file->sb;

    for (size_t i = first; i < file->npages; i++)
    {
        if (!file->pages[i])
            continue;
        pmm_free_frame(file->pages[i]);
        file->pages[i] = 0;
        file->nr_frames--;
        shmem_account_page(-1);
        if (tmpfs && tmpfs->nr_pages > 0)
            tmpfs->nr_pages--;
    }
}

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
    if (pos >= file->size)
        return 0;  /* EOF */
    to_read = file->size - pos;
    if (count < to_read)
        to_read = count;

    while (done < to_read)
    {
        size_t idx = (pos + done) / TMPFS_PAGE;
        size_t in_page = (pos + done) % TMPFS_PAGE;
        size_t chunk = TMPFS_PAGE - in_page;

        if (chunk > to_read - done)
            chunk = to_read - done;
        if (idx < file->npages && file->pages[idx])
            memcpy((uint8_t *)buf + done,
                   (const uint8_t *)phys_to_virt(file->pages[idx]) + in_page,
                   chunk);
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

int tmpfs_read_file(const char *path, void *buf, size_t count, size_t *read_count, off_t offset)
{
    tmpfs_file_t *file;
    int err;

    if (read_count)
        *read_count = 0;
    if (!path)
        return -EINVAL;
    file = tmpfs_file_at(path, &err);
    if (!file)
        return err;
    return tmpfs_file_read(file, buf, count, read_count, offset);
}

/* Make pages[] hold at least @need slots (geometric growth). */
int tmpfs_reserve_slots(tmpfs_file_t *file, size_t need)
{
    size_t cap;
    uintptr_t *slots;

    if (need <= file->npages)
        return 0;
    if (need > TMPFS_MAX_WRITE_PAGES)
        return -EFBIG;
    cap = file->npages ? file->npages : 4;
    while (cap < need)
        cap *= 2;
    if (cap > TMPFS_MAX_WRITE_PAGES)
        cap = TMPFS_MAX_WRITE_PAGES;
    slots = (uintptr_t *)kcalloc(cap, sizeof(*slots));
    if (!slots)
        return -ENOMEM;
    if (file->pages)
    {
        memcpy(slots, file->pages, file->npages * sizeof(*slots));
        kfree(file->pages);
    }
    file->pages = slots;
    file->npages = cap;
    return 0;
}

/* The frame for page @idx, allocated (zeroed and charged) on first use. */
uint8_t *tmpfs_page_for_write(tmpfs_file_t *file, size_t idx, int *err)
{
    tmpfs_data_t *tmpfs = file->sb;
    uintptr_t phys;

    if (file->pages[idx])
        return (uint8_t *)phys_to_virt(file->pages[idx]);
    if (tmpfs && tmpfs->nr_pages >= tmpfs->max_pages)
    {
        *err = -ENOSPC;
        return NULL;
    }
    /* The fs-op lock is held: reclaim may not come back into a filesystem. */
    phys = mm_alloc_frame(GFP_NOFS);
    if (!phys)
    {
        *err = -ENOSPC;
        return NULL;
    }
    paging_zero_phys_page(phys);
    file->pages[idx] = phys;
    file->nr_frames++;
    shmem_account_page(1);
    if (tmpfs)
        tmpfs->nr_pages++;
    return (uint8_t *)phys_to_virt(phys);
}

int tmpfs_file_write(tmpfs_file_t *file, const void *buf, size_t count,
                            size_t *written_count, off_t offset)
{
    size_t pos;
    size_t done = 0;
    int ret;

    if (written_count)
        *written_count = 0;
    if (!buf || offset < 0)
        return -EINVAL;

    if (count == 0)
        return 0;

    pos = (size_t)offset;
    if (pos > TMPFS_MAX_WRITE_PAGES * TMPFS_PAGE ||
        count > TMPFS_MAX_WRITE_PAGES * TMPFS_PAGE - pos)
        return -EFBIG;
    ret = tmpfs_reserve_slots(file, (pos + count + TMPFS_PAGE - 1) / TMPFS_PAGE);
    if (ret != 0)
        return ret;

    /* Linux generic_perform_write: a short write stops at the first error. */
    while (done < count)
    {
        size_t idx = (pos + done) / TMPFS_PAGE;
        size_t in_page = (pos + done) % TMPFS_PAGE;
        size_t chunk = TMPFS_PAGE - in_page;
        uint8_t *page;
        int err = 0;

        if (chunk > count - done)
            chunk = count - done;
        page = tmpfs_page_for_write(file, idx, &err);
        if (!page)
        {
            if (done == 0)
                return err;
            break;
        }
        memcpy(page + in_page, (const uint8_t *)buf + done, chunk);
        done += chunk;
    }

    if (pos + done > file->size)
        file->size = pos + done;
    tmpfs_times_modified(&file->times);
    if (written_count)
        *written_count = done;
    
    return 0;
}

int tmpfs_write_file(const char *path, const void *buf, size_t count, size_t *written_count, off_t offset)
{
    tmpfs_file_t *file;
    int err;

    if (written_count)
        *written_count = 0;
    if (!path)
        return -EINVAL;
    file = tmpfs_file_at(path, &err);
    if (!file)
        return err;
    return tmpfs_file_write(file, buf, count, written_count, offset);
}

/*
 * Set a regular file's length (Linux shmem_setattr()). A longer file reads
 * zeros past the old end without allocating; a shorter one frees whole pages
 * past the new end and zeroes the rest of the last page, so growing it again
 * shows zeros.
 */
void tmpfs_file_truncate(tmpfs_file_t *file, size_t length)
{
    if (length < file->size)
    {
        size_t keep = (length + TMPFS_PAGE - 1) / TMPFS_PAGE;
        size_t tail = length % TMPFS_PAGE;

        tmpfs_free_pages_from(file, keep);
        if (tail != 0 && keep - 1 < file->npages && file->pages[keep - 1])
            memset((uint8_t *)phys_to_virt(file->pages[keep - 1]) + tail, 0,
                   TMPFS_PAGE - tail);
    }
    file->size = length;
    tmpfs_times_modified(&file->times);
}

int tmpfs_truncate(const char *path, size_t length)
{
    tmpfs_file_t *file;
    int err;

    if (!path)
        return -EINVAL;
    file = tmpfs_file_at(path, &err);
    if (!file)
        return err;
    tmpfs_file_truncate(file, length);
    return 0;
}

/* vfs_inode_ops: a file by number, named or orphaned, or a directory. */
int tmpfs_iread(struct inode *inode, void *buf, size_t count, size_t *done,
                       off_t offset)
{
    tmpfs_file_t *file = tmpfs_file_by_ino(inode->i_ino);

    if (!file)
        return -ENOENT;
    return tmpfs_file_read(file, buf, count, done, offset);
}

int tmpfs_iwrite(struct inode *inode, const void *buf, size_t count,
                        size_t *done, off_t offset)
{
    tmpfs_file_t *file = tmpfs_file_by_ino(inode->i_ino);

    if (!file)
        return -ENOENT;
    return tmpfs_file_write(file, buf, count, done, offset);
}

int tmpfs_itruncate(struct inode *inode, size_t length)
{
    tmpfs_file_t *file = tmpfs_file_by_ino(inode->i_ino);

    if (!file)
        return -ENOENT;
    tmpfs_file_truncate(file, length);
    return 0;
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
    tmpfs_file_t *file = tmpfs_file_by_ino(inode->i_ino);
    uint64_t end = offset + len;
    size_t idx;
    int ret;

    if (!file)
        return -ENOENT;
    if (mode & ~(TMPFS_FALLOC_KEEP_SIZE | TMPFS_FALLOC_PUNCH_HOLE))
        return -EOPNOTSUPP;
    if (end > (uint64_t)TMPFS_MAX_WRITE_PAGES * TMPFS_PAGE)
        return -EFBIG;
    if (mode & TMPFS_FALLOC_PUNCH_HOLE)
    {
        for (idx = offset / TMPFS_PAGE; idx < file->npages && idx * TMPFS_PAGE < end; idx++)
        {
            uint64_t from = idx * TMPFS_PAGE > offset ? idx * TMPFS_PAGE : offset;
            uint64_t to = (idx + 1) * TMPFS_PAGE < end ? (idx + 1) * TMPFS_PAGE : end;

            if (file->pages[idx])
                memset((uint8_t *)phys_to_virt(file->pages[idx]) + from % TMPFS_PAGE,
                       0, to - from);
        }
        tmpfs_times_modified(&file->times);
        return 0;
    }
    ret = tmpfs_reserve_slots(file, (size_t)((end + TMPFS_PAGE - 1) / TMPFS_PAGE));
    if (ret != 0)
        return ret;
    for (idx = offset / TMPFS_PAGE; idx * TMPFS_PAGE < end; idx++)
    {
        if (!tmpfs_page_for_write(file, idx, &ret))
            return ret;
    }
    if (!(mode & TMPFS_FALLOC_KEEP_SIZE) && end > file->size)
    {
        file->size = (size_t)end;
        tmpfs_times_modified(&file->times);
    }
    return 0;
}

