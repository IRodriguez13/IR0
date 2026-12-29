/* SPDX-License-Identifier: GPL-3.0-only */
/**
 * IR0 Kernel — Core system software
 * Copyright (C) 2026  Iván Rodriguez
 *
 * File: file.c
 * Description: simplefs: the contents of a file.
 */

#include "simplefs_internal.h"

int simplefs_read_entry(simplefs_entry_t *e, void *buf, size_t count, size_t *bytes_read, off_t offset)
{
    size_t avail;
    size_t to_read;

    if (e->is_dir)
        return -EISDIR;
    if (offset < 0)
        return -EINVAL;
    if ((size_t)offset >= e->size)
        return 0;

    avail = e->size - (size_t)offset;
    to_read = (count < avail) ? count : avail;
    if (to_read > 0 && e->data)
        memcpy(buf, e->data + offset, to_read);
    if (bytes_read)
        *bytes_read = to_read;
    return 0;
}

int simplefs_write_entry(simplefs_entry_t *e, const void *buf, size_t count, size_t *bytes_written, off_t offset)
{
    size_t new_size;
    uint8_t *new_data;

    if (e->is_dir)
        return -EISDIR;
    if (offset < 0)
        return -EINVAL;
    if (count == 0)
        return 0;

    if ((size_t)offset > SIMPLEFS_MAX_FILE_SIZE ||
        count > SIMPLEFS_MAX_FILE_SIZE - (size_t)offset)
        return -EFBIG;
    new_size = (size_t)offset + count;

    if (new_size > e->size)
    {
        new_data = (uint8_t *)kmalloc(new_size);
        if (!new_data)
            return -ENOMEM;
        if (e->data)
        {
            memcpy(new_data, e->data, e->size);
            kfree(e->data);
        }
        if (new_size > e->size)
            memset(new_data + e->size, 0, new_size - e->size);
        e->data = new_data;
        e->size = new_size;
    }

    memcpy(e->data + offset, buf, count);
    e->mtime = (time_t)(clock_get_uptime_milliseconds() / 1000);
    if (bytes_written)
        *bytes_written = count;
    return 0;
}

int simplefs_truncate_entry(simplefs_entry_t *e, size_t length)
{
    uint8_t *new_data = NULL;

    if (e->is_dir)
        return -EISDIR;
    if (length > SIMPLEFS_MAX_FILE_SIZE)
        return -EFBIG;
    if (length == 0)
    {
        if (e->data)
            kfree(e->data);
        e->data = NULL;
        e->size = 0;
        return 0;
    }

    new_data = (uint8_t *)kmalloc(length);
    if (!new_data)
        return -ENOMEM;
    if (e->data)
    {
        size_t copy = (e->size < length) ? e->size : length;
        memcpy(new_data, e->data, copy);
        if (copy < length)
            memset(new_data + copy, 0, length - copy);
        kfree(e->data);
    }
    else
    {
        memset(new_data, 0, length);
    }

    e->data = new_data;
    e->size = length;
    return 0;
}

int simplefs_iread(struct inode *inode, void *buf,
                          size_t count, size_t *done, off_t offset)
{
    simplefs_entry_t *e = simplefs_entry_by_ino(inode);

    return e ? simplefs_read_entry(e, buf, count, done, offset) : -ENOENT;
}

int simplefs_iwrite(struct inode *inode, const void *buf,
                           size_t count, size_t *done, off_t offset)
{
    simplefs_entry_t *e = simplefs_entry_by_ino(inode);

    return e ? simplefs_write_entry(e, buf, count, done, offset) : -ENOENT;
}

int simplefs_itruncate(struct inode *inode,
                              size_t length)
{
    simplefs_entry_t *e = simplefs_entry_by_ino(inode);

    return e ? simplefs_truncate_entry(e, length) : -ENOENT;
}

const struct inode_io_operations simplefs_io_ops = {
    .page_cache = true,
    .read = simplefs_iread,
    .write = simplefs_iwrite,
    .truncate = simplefs_itruncate,
};
