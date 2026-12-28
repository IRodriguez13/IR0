/* SPDX-License-Identifier: GPL-3.0-only */
/**
 * IR0 Kernel — Core system software
 * Copyright (C) 2026  Iván Rodriguez
 *
 * File: inode.c
 * Description: simplefs inode operations
 */

#include "simplefs_internal.h"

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

/*
 * inode_operations.lookup: the store is flat, so only the root holds names;
 * a name below an entry is ENOTSUPP, as its path is.
 */
int simplefs_ilookup(struct inode *dir, const char *name, stat_t *buf)
{
    simplefs_mount_t *mnt = dir->i_sb->s_fs_info;
    simplefs_entry_t *e;

    if (!mnt || !mnt->store)
        return -ENOENT;
    if (dir->i_ino != 0)
        return -ENOTSUPP;
    e = simplefs_find_entry(mnt->store, name);
    if (!e)
        return -ENOENT;
    memset(buf, 0, sizeof(*buf));
    return simplefs_stat_entry(e, buf);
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

void simplefs_ievict(struct inode *inode)
{
    simplefs_entry_t *e = simplefs_entry_by_ino(inode);

    if (e && !e->name[0])
        simplefs_entry_free(e);
}

static int simplefs_isetattr(struct inode *inode, const struct iattr *ia)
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

const struct inode_operations simplefs_inode_ops = {
    .lookup = simplefs_ilookup,
    .stat = simplefs_istat,
    .readdir = simplefs_ireaddir,
    .create = simplefs_icreate,
    .mkdir = simplefs_imkdir,
    .unlink = simplefs_iunlink,
    .rmdir = simplefs_irmdir,
    .setattr = simplefs_isetattr,
};

const struct inode_io_operations simplefs_io_ops = {
    .read = simplefs_iread,
    .write = simplefs_iwrite,
    .truncate = simplefs_itruncate,
};
