/* SPDX-License-Identifier: GPL-3.0-only */
/**
 * IR0 Kernel — Core system software
 * Copyright (C) 2026  Iván Rodriguez
 *
 * File: namei.c
 * Description: simplefs: names, made, moved and removed.
 */

#include "simplefs_internal.h"

int simplefs_iname(struct inode *dir, const char *name, char *out, size_t out_sz)
{
    simplefs_entry_t *e;
    size_t plen;

    if (!name || !name[0] || strchr(name, '/'))
        return -EINVAL;
    if (dir->i_ino == 0)
    {
        if (strlen(name) >= out_sz)
            return -ENAMETOOLONG;
        memcpy(out, name, strlen(name) + 1);
        return 0;
    }
    e = simplefs_entry_by_ino(dir);
    if (!e || !e->is_dir)
        return -ENOTDIR;
    plen = strlen(e->name);
    if (plen + 1 + strlen(name) >= out_sz)
        return -ENAMETOOLONG;
    memcpy(out, e->name, plen);
    out[plen] = '/';
    memcpy(out + plen + 1, name, strlen(name) + 1);
    return 0;
}

int simplefs_imkdir(struct inode *dir, const char *name, mode_t mode)
{
    simplefs_mount_t *mnt = dir->i_sb->s_fs_info;
    simplefs_entry_t *e;
    char full[SIMPLEFS_MAX_NAME_LEN + 1];
    const struct ir0_task_cred *cr = ir0_current_cred();
    int ret = simplefs_iname(dir, name, full, sizeof(full));

    if (ret != 0)
        return ret;
    if (!mnt || !mnt->store)
        return -ENODEV;
    if (simplefs_find_entry(mnt->store, full))
        return -EEXIST;
    e = simplefs_alloc_entry(mnt->store);
    if (!e)
        return -ENOSPC;
    e->is_dir = 1;
    e->mode = S_IFDIR | ((mode & 0777) & ~(cr ? cr->umask : 0));
    e->uid = cr ? cr->euid : ROOT_UID;
    e->gid = cr ? cr->egid : ROOT_GID;
    strncpy(e->name, full, sizeof(e->name) - 1);
    e->name[sizeof(e->name) - 1] = '\0';
    return 0;
}

int simplefs_icreate(struct inode *dir, const char *name, mode_t mode)
{
    simplefs_mount_t *mnt = dir->i_sb->s_fs_info;
    simplefs_entry_t *e;
    char full[SIMPLEFS_MAX_NAME_LEN + 1];
    const struct ir0_task_cred *cr = ir0_current_cred();
    int ret = simplefs_iname(dir, name, full, sizeof(full));

    if (ret != 0)
        return ret;
    if (!mnt || !mnt->store)
        return -ENODEV;
    e = simplefs_find_entry(mnt->store, full);
    if (e)
        return e->is_dir ? -EISDIR : 0;
    e = simplefs_alloc_entry(mnt->store);
    if (!e)
        return -ENOSPC;
    e->mode = S_IFREG | ((mode & 0777) & ~(cr ? cr->umask : 0));
    e->uid = cr ? cr->euid : ROOT_UID;
    e->gid = cr ? cr->egid : ROOT_GID;
    strncpy(e->name, full, sizeof(e->name) - 1);
    e->name[sizeof(e->name) - 1] = '\0';
    return 0;
}

int simplefs_iunlink(struct inode *dir, const char *name)
{
    simplefs_mount_t *mnt = dir->i_sb->s_fs_info;
    simplefs_entry_t *e;
    char full[SIMPLEFS_MAX_NAME_LEN + 1];
    int ret = simplefs_iname(dir, name, full, sizeof(full));

    if (ret != 0)
        return ret;
    e = mnt && mnt->store ? simplefs_find_entry(mnt->store, full) : NULL;
    if (!e)
        return -ENOENT;
    if (e->is_dir)
        return -EISDIR;
    if (inode_orphan(mnt->sb, e->ino))
    {
        e->name[0] = '\0';
        return 0;
    }
    simplefs_entry_free(e);
    return 0;
}

int simplefs_irmdir(struct inode *dir, const char *name)
{
    simplefs_mount_t *mnt = dir->i_sb->s_fs_info;
    simplefs_entry_t *e;
    char full[SIMPLEFS_MAX_NAME_LEN + 1];
    int ret = simplefs_iname(dir, name, full, sizeof(full));

    if (ret != 0)
        return ret;
    e = mnt && mnt->store ? simplefs_find_entry(mnt->store, full) : NULL;
    if (!e)
        return -ENOENT;
    if (!e->is_dir)
        return -ENOTDIR;
    memset(e, 0, sizeof(*e));
    return 0;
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
