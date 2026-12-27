/* SPDX-License-Identifier: GPL-3.0-only */
/**
 * IR0 Kernel — Core system software
 * Copyright (C) 2026  Iván Rodriguez
 *
 * File: file.c
 * Description: simplefs file contents
 */

#include "simplefs_internal.h"



int simplefs_stat_entry(simplefs_entry_t *e, stat_t *buf)
{
    memset(buf, 0, sizeof(*buf));

    buf->st_mode = e->mode;
    buf->st_uid = e->uid;
    buf->st_gid = e->gid;
    buf->st_size = (off_t)e->size;
    buf->st_ino = e->ino;
    buf->st_nlink = e->name[0] ? 1 : 0;
    buf->st_mtime = e->mtime;
    return 0;
}

/* The mount root is number 0, as its path stat reports. */
void simplefs_root_stat(stat_t *buf)
{
    memset(buf, 0, sizeof(*buf));
    buf->st_mode = S_IFDIR | 0755;
    buf->st_nlink = 1;
}

int simplefs_stat(const char *path, stat_t *buf)
{
    char name[SIMPLEFS_MAX_NAME_LEN + 1];
    int at_root = 0;
    int rc = 0;
    simplefs_mount_t *mnt;
    simplefs_entry_t *e;

    if (!buf)
        return -EFAULT;
    mnt = simplefs_context_mount(path, name, &at_root, &rc);
    if (!mnt)
        return rc;

    memset(buf, 0, sizeof(*buf));
    if (at_root)
    {
        simplefs_root_stat(buf);
        return 0;
    }

    e = simplefs_find_entry(mnt->store, name);
    if (!e)
        return -ENOENT;
    return simplefs_stat_entry(e, buf);
}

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

int simplefs_read(const char *path, void *buf, size_t count, size_t *bytes_read, off_t offset)
{
    char name[SIMPLEFS_MAX_NAME_LEN + 1];
    int at_root = 0;
    int rc = 0;
    simplefs_mount_t *mnt;
    simplefs_entry_t *e;

    if (!buf)
        return -EFAULT;
    if (bytes_read)
        *bytes_read = 0;
    mnt = simplefs_context_mount(path, name, &at_root, &rc);
    if (!mnt)
        return rc;
    if (at_root)
        return -EISDIR;

    e = simplefs_find_entry(mnt->store, name);
    if (!e)
        return -ENOENT;
    return simplefs_read_entry(e, buf, count, bytes_read, offset);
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

int simplefs_write(const char *path, const void *buf, size_t count, size_t *bytes_written, off_t offset)
{
    char name[SIMPLEFS_MAX_NAME_LEN + 1];
    int at_root = 0;
    int rc = 0;
    simplefs_mount_t *mnt;
    simplefs_entry_t *e;

    if (!buf)
        return -EFAULT;
    if (bytes_written)
        *bytes_written = 0;
    mnt = simplefs_context_mount(path, name, &at_root, &rc);
    if (!mnt)
        return rc;
    if (at_root)
        return -EISDIR;

    e = simplefs_find_entry(mnt->store, name);
    if (!e)
        return -ENOENT;
    return simplefs_write_entry(e, buf, count, bytes_written, offset);
}

int simplefs_chown(const char *path, uid_t owner, gid_t group)
{
    char name[SIMPLEFS_MAX_NAME_LEN + 1];
    int at_root = 0;
    int rc = 0;
    simplefs_mount_t *mnt;
    simplefs_entry_t *e;

    mnt = simplefs_context_mount(path, name, &at_root, &rc);
    if (!mnt)
        return rc;
    if (at_root)
        return 0;

    e = simplefs_find_entry(mnt->store, name);
    if (!e)
        return -ENOENT;
    e->uid = owner;
    e->gid = group;
    return 0;
}

int simplefs_chmod(const char *path, mode_t mode)
{
    char name[SIMPLEFS_MAX_NAME_LEN + 1];
    int at_root = 0;
    int rc = 0;
    simplefs_mount_t *mnt;
    simplefs_entry_t *e;

    mnt = simplefs_context_mount(path, name, &at_root, &rc);
    if (!mnt)
        return rc;
    if (at_root)
        return 0;

    e = simplefs_find_entry(mnt->store, name);
    if (!e)
        return -ENOENT;
    e->mode = (e->mode & ~0777) | (mode & 0777);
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

int simplefs_truncate(const char *path, size_t length)
{
    char name[SIMPLEFS_MAX_NAME_LEN + 1];
    int at_root = 0;
    int rc = 0;
    simplefs_mount_t *mnt;
    simplefs_entry_t *e;

    mnt = simplefs_context_mount(path, name, &at_root, &rc);
    if (!mnt)
        return rc;
    if (at_root)
        return -EISDIR;

    e = simplefs_find_entry(mnt->store, name);
    if (!e)
        return -ENOENT;
    return simplefs_truncate_entry(e, length);
}
