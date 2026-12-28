/* SPDX-License-Identifier: GPL-3.0-only */
/**
 * IR0 Kernel — Core system software
 * Copyright (C) 2026  Iván Rodriguez
 *
 * File: inode.c
 * Description: simplefs: inodes and their attributes.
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

/* inode_operations: a file of the mount @sb by number, named or orphaned. */
simplefs_entry_t *simplefs_entry_by_ino(struct inode *inode)
{
    simplefs_mount_t *mnt = inode->i_sb->s_fs_info;
    ino_t ino = inode->i_ino;

    if (!mnt || !mnt->store || ino == 0)
        return NULL;
    for (int i = 0; i < SIMPLEFS_MAX_ENTRIES; i++)
    {
        if (mnt->store->entries[i].in_use && mnt->store->entries[i].ino == ino)
            return &mnt->store->entries[i];
    }
    return NULL;
}

int simplefs_istat(struct inode *inode, stat_t *buf)
{
    simplefs_entry_t *e = simplefs_entry_by_ino(inode);

    if (!e && inode->i_ino == 0)
    {
        simplefs_root_stat(buf);
        return 0;
    }
    return e ? simplefs_stat_entry(e, buf) : -ENOENT;
}

void simplefs_ievict(struct inode *inode)
{
    simplefs_entry_t *e = simplefs_entry_by_ino(inode);

    if (e && !e->name[0])
        simplefs_entry_free(e);
}

int simplefs_isetattr(struct inode *inode, const struct iattr *ia)
{
    simplefs_entry_t *e = simplefs_entry_by_ino(inode);

    if (ia->ia_valid & (ATTR_ATIME | ATTR_MTIME))
        return -ENOSYS;
    /* The root keeps the owner and the mode it has. */
    if (!e)
        return inode->i_ino == 0 ? 0 : -ENOENT;
    if (ia->ia_valid & ATTR_UID)
        e->uid = ia->ia_uid;
    if (ia->ia_valid & ATTR_GID)
        e->gid = ia->ia_gid;
    if (ia->ia_valid & ATTR_MODE)
        e->mode = (e->mode & ~0777) | (ia->ia_mode & 0777);
    return 0;
}
