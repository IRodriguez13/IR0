/* SPDX-License-Identifier: GPL-3.0-only */
/**
 * IR0 Kernel — Core system software
 * Copyright (C) 2026  Iván Rodriguez
 *
 * File: namei.c
 * Description: tmpfs: names, made, moved and removed.
 */

#include "tmpfs_internal.h"

int tmpfs_imkdir(struct inode *dir, const char *name, mode_t mode)
{
    tmpfs_data_t *tmpfs = dir->i_sb->s_fs_info;
    tmpfs_inode_t *parent = tmpfs_dir_by_ino(tmpfs, dir->i_ino);
    tmpfs_inode_t *node;
    const struct ir0_task_cred *cr = ir0_current_cred();
    mode_t umask_value = (mode_t)(cr ? cr->umask : DEFAULT_UMASK);

    if (!parent || !parent->is_dir)
        return -ENOTDIR;
    if (!name[0] || strlen(name) > TMPFS_MAX_NAME_LEN)
        return -EINVAL;
    if (tmpfs_child_named(parent, name))
        return -EEXIST;
    node = tmpfs_alloc_inode(tmpfs);
    if (!node)
        return -ENOSPC;
    node->mode = S_IFDIR | ((mode & 01777) & ~umask_value);
    node->uid = cr ? cr->euid : ROOT_UID;
    node->gid = cr ? cr->egid : ROOT_GID;
    node->is_dir = true;
    strncpy(node->name, name, TMPFS_MAX_NAME_LEN);
    node->name[TMPFS_MAX_NAME_LEN] = '\0';
    tmpfs_add_child(parent, node);
    tmpfs_dir_hash(node);
    return 0;
}

int tmpfs_new_in(struct inode *dir, const char *name, mode_t mode,
			dev_t rdev, tmpfs_file_t **out)
{
    tmpfs_data_t *tmpfs = dir->i_sb->s_fs_info;
    tmpfs_inode_t *parent = tmpfs_dir_by_ino(tmpfs, dir->i_ino);
    tmpfs_inode_t *node;
    tmpfs_file_t *file;
    const struct ir0_task_cred *cr = ir0_current_cred();

    if (!parent || !parent->is_dir)
        return -ENOTDIR;
    if (!name[0] || strlen(name) > TMPFS_MAX_NAME_LEN)
        return -EINVAL;
    if (tmpfs_child_named(parent, name))
        return -EEXIST;
    node = tmpfs_alloc_inode(tmpfs);
    if (!node)
        return -ENOSPC;
    file = kmalloc(sizeof(*file));
    if (!file)
    {
        tmpfs_drop_inode(tmpfs, node);
        return -ENOMEM;
    }
    memset(file, 0, sizeof(*file));
    file->ino = node->ino;
    file->mode = (uint16_t)((mode & S_IFMT) | (mode & 07777));
    file->rdev = rdev;
    file->uid = cr ? cr->euid : ROOT_UID;
    file->gid = cr ? cr->egid : ROOT_GID;
    tmpfs_times_new(&file->times);
    file->nlink = 1;
    file->sb = tmpfs;
    file->hnext = *tmpfs_file_slot(file->ino);
    *tmpfs_file_slot(file->ino) = file;
    node->file = file;
    node->is_dir = false;
    strncpy(node->name, name, TMPFS_MAX_NAME_LEN);
    node->name[TMPFS_MAX_NAME_LEN] = '\0';
    tmpfs_add_child(parent, node);
    if (out)
        *out = file;
    return 0;
}

int tmpfs_icreate(struct inode *dir, const char *name, mode_t mode)
{
    const struct ir0_task_cred *cr = ir0_current_cred();
    mode_t umask_value = (mode_t)(cr ? cr->umask : DEFAULT_UMASK);

    return tmpfs_new_in(dir, name, S_IFREG | (mode & ~umask_value & 07777), 0,
			NULL);
}

int tmpfs_imknod(struct inode *dir, const char *name, mode_t mode, dev_t rdev)
{
    return tmpfs_new_in(dir, name, mode, rdev, NULL);
}

int tmpfs_iunlink(struct inode *dir, const char *name)
{
    tmpfs_data_t *tmpfs = dir->i_sb->s_fs_info;
    tmpfs_inode_t *parent = tmpfs_dir_by_ino(tmpfs, dir->i_ino);
    tmpfs_inode_t *node;

    if (!parent || !parent->is_dir)
        return -ENOTDIR;
    node = tmpfs_child_named(parent, name);
    if (!node)
        return -ENOENT;
    if (node->is_dir)
        return -EISDIR;
    if (node == tmpfs->root)
        return -EINVAL;
    tmpfs_free_inode(tmpfs, node);
    return 0;
}

int tmpfs_irmdir(struct inode *dir, const char *name)
{
    tmpfs_data_t *tmpfs = dir->i_sb->s_fs_info;
    tmpfs_inode_t *parent = tmpfs_dir_by_ino(tmpfs, dir->i_ino);
    tmpfs_inode_t *node;

    if (!parent || !parent->is_dir)
        return -ENOTDIR;
    node = tmpfs_child_named(parent, name);
    if (!node)
        return -ENOENT;
    if (!node->is_dir)
        return -ENOTDIR;
    if (node == tmpfs->root)
        return -EINVAL;
    if (node->children)
        return -ENOTEMPTY;
    tmpfs_free_inode(tmpfs, node);
    return 0;
}

int tmpfs_irename(struct inode *old_dir, const char *old_name,
			 struct inode *new_dir, const char *new_name)
{
    tmpfs_data_t *tmpfs = old_dir->i_sb->s_fs_info;
    tmpfs_inode_t *oparent;
    tmpfs_inode_t *nparent;
    tmpfs_inode_t *node;
    tmpfs_inode_t *victim;
    tmpfs_inode_t *up;

    if (new_dir->i_sb != old_dir->i_sb)
        return -EXDEV;
    oparent = tmpfs_dir_by_ino(tmpfs, old_dir->i_ino);
    nparent = tmpfs_dir_by_ino(tmpfs, new_dir->i_ino);
    if (!oparent || !nparent || !oparent->is_dir || !nparent->is_dir)
        return -ENOTDIR;
    node = tmpfs_child_named(oparent, old_name);
    if (!node)
        return -ENOENT;
    if (node == tmpfs->root)
        return -EBUSY;
    if (!new_name[0] || strlen(new_name) > TMPFS_MAX_NAME_LEN)
        return -EINVAL;
    victim = tmpfs_child_named(nparent, new_name);
    if (victim == node)
        return 0;
    if (victim && victim->is_dir != node->is_dir)
        return victim->is_dir ? -EISDIR : -ENOTDIR;
    if (victim && victim->children)
        return -ENOTEMPTY;
    for (up = nparent; up; up = up->parent)
    {
        if (up == node)
            return -EINVAL;
    }
    /* Nothing fails from here on. */
    if (victim)
        tmpfs_free_inode(tmpfs, victim);
    tmpfs_del_child(node);
    strncpy(node->name, new_name, TMPFS_MAX_NAME_LEN);
    node->name[TMPFS_MAX_NAME_LEN] = '\0';
    tmpfs_add_child(nparent, node);
    return 0;
}

int tmpfs_isymlink(struct inode *dir, const char *name, const char *target)
{
    tmpfs_file_t *file = NULL;
    size_t len = strlen(target);
    size_t done = 0;
    int ret = tmpfs_new_in(dir, name, S_IFLNK | 0777, 0, &file);

    if (ret != 0 || len == 0)
        return ret;
    ret = tmpfs_file_write(file, target, len, &done, 0);
    if (ret == 0 && done != len)
        ret = -ENOSPC;
    if (ret != 0)
        (void)tmpfs_iunlink(dir, name);
    return ret;
}

int tmpfs_ireadlink(struct inode *inode, char *buf, size_t buflen)
{
    tmpfs_file_t *file = tmpfs_file_by_ino(inode->i_ino);
    size_t done = 0;
    int ret;

    if (!file || !S_ISLNK(file->mode))
        return -EINVAL;
    ret = tmpfs_file_read(file, buf, buflen - 1, &done, 0);
    if (ret != 0)
        return ret;
    buf[done] = '\0';
    return (int)file->size;
}

/* inode_operations.lookup: the name @name in directory @dir. */
int tmpfs_ilookup(struct inode *dir, const char *name, stat_t *buf)
{
    tmpfs_inode_t *node = tmpfs_dir_by_ino(dir->i_sb->s_fs_info, dir->i_ino);
    tmpfs_inode_t *child;

    if (!node || !node->is_dir)
        return -ENOTDIR;
    for (child = node->children; child; child = child->sibling)
    {
        if (strcmp(child->name, name) == 0)
        {
            tmpfs_node_stat(child, buf);
            return 0;
        }
    }
    return -ENOENT;
}

/*
 * inode_operations.tmpfile (Linux shmem_tmpfile()): a file in no directory,
 * link count 0, freed by tmpfs_ievict() unless tmpfs_ilink() names it.
 */
int tmpfs_itmpfile(struct inode *dir, mode_t mode, stat_t *st)
{
    tmpfs_data_t *tmpfs = dir->i_sb->s_fs_info;
    tmpfs_inode_t *node = tmpfs_dir_by_ino(tmpfs, dir->i_ino);
    const struct ir0_task_cred *cr = ir0_current_cred();
    tmpfs_file_t *file;

    if (!node || !node->is_dir)
        return -ENOTDIR;
    file = kmalloc(sizeof(*file));
    if (!file)
        return -ENOMEM;
    file->ino = ++tmpfs_last_ino;
    file->mode = (uint16_t)(S_IFREG | (mode & 07777));
    file->uid = cr ? cr->euid : ROOT_UID;
    file->gid = cr ? cr->egid : ROOT_GID;
    tmpfs_times_new(&file->times);
    file->nlink = 0;
    file->sb = tmpfs;
    file->hnext = *tmpfs_file_slot(file->ino);
    *tmpfs_file_slot(file->ino) = file;
    tmpfs_file_stat(file, st);
    return 0;
}

/* inode_operations.link: the name @name in @dir for the open file @inode. */
int tmpfs_ilink(struct inode *inode, struct inode *dir,
                       const char *name)
{
    tmpfs_data_t *tmpfs = dir->i_sb->s_fs_info;
    tmpfs_inode_t *parent = tmpfs_dir_by_ino(tmpfs, dir->i_ino);
    tmpfs_file_t *file = tmpfs_file_by_ino(inode->i_ino);
    tmpfs_inode_t *dst;

    if (!parent || !parent->is_dir)
        return -ENOTDIR;
    if (!file)
        return -EPERM;
    if (strlen(name) > TMPFS_MAX_NAME_LEN)
        return -ENAMETOOLONG;
    dst = tmpfs_alloc_inode(tmpfs);
    if (!dst)
        return -ENOSPC;
    dst->is_dir = false;
    dst->file = file;
    file->nlink++;
    file->times.ctime = clock_get_current_time();
    strncpy(dst->name, name, TMPFS_MAX_NAME_LEN);
    dst->name[TMPFS_MAX_NAME_LEN] = '\0';
    tmpfs_add_child(parent, dst);
    return 0;
}

const struct inode_operations tmpfs_inode_ops = {
    .lookup = tmpfs_ilookup,
    .stat = tmpfs_istat,
    .tmpfile = tmpfs_itmpfile,
    .link = tmpfs_ilink,
    .setattr = tmpfs_isetattr,
    .setxattr = tmpfs_isetxattr,
    .getxattr = tmpfs_igetxattr,
    .listxattr = tmpfs_ilistxattr,
    .removexattr = tmpfs_iremovexattr,
    .readdir = tmpfs_ireaddir,
    .create = tmpfs_icreate,
    .mkdir = tmpfs_imkdir,
    .unlink = tmpfs_iunlink,
    .rmdir = tmpfs_irmdir,
    .rename = tmpfs_irename,
    .symlink = tmpfs_isymlink,
    .readlink = tmpfs_ireadlink,
    .mknod = tmpfs_imknod,
};
