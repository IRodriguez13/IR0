/* SPDX-License-Identifier: GPL-3.0-only */
/**
 * IR0 Kernel — Core system software
 * Copyright (C) 2026  Iván Rodriguez
 *
 * File: dir.c
 * Description: tmpfs names: create, unlink, rename and readdir
 */

#include "tmpfs_internal.h"

/* A new file or directory: the three times are now. */
tmpfs_inode_t *tmpfs_alloc_inode(tmpfs_data_t *tmpfs)
{
    tmpfs_inode_t *inode;

    if (!tmpfs || tmpfs->nr_inodes >= tmpfs->max_inodes)
        return NULL;
    inode = (tmpfs_inode_t *)kmalloc(sizeof(*inode));
    if (!inode)
        return NULL;
    memset(inode, 0, sizeof(*inode));
    inode->ino = ++tmpfs_last_ino;
    tmpfs_times_new(&inode->times);
    tmpfs->nr_inodes++;
    return inode;
}

tmpfs_inode_t *tmpfs_dir_by_ino(tmpfs_data_t *tmpfs, ino_t ino)
{
    tmpfs_inode_t *dir;

    if (ino == TMPFS_ROOT_INO)
        return tmpfs ? tmpfs->root : NULL;
    for (dir = tmpfs_dirs[ino % TMPFS_FILE_BUCKETS]; dir; dir = dir->hnext)
    {
        if (dir->ino == ino)
            return dir;
    }
    return NULL;
}

/* Give back an inode that was never linked into a directory. */
tmpfs_file_t **tmpfs_file_slot(uint32_t ino)
{
    return &tmpfs_files[ino % TMPFS_FILE_BUCKETS];
}

tmpfs_file_t *tmpfs_file_by_ino(ino_t ino)
{
    tmpfs_file_t *file;

    for (file = *tmpfs_file_slot((uint32_t)ino); file; file = file->hnext)
    {
        if (file->ino == ino)
            return file;
    }
    return NULL;
}

void tmpfs_add_child(tmpfs_inode_t *parent, tmpfs_inode_t *inode)
{
    tmpfs_inode_t **link = &parent->children;

    /* A renamed name keeps its number: it goes to its place by it. */
    while (*link && (*link)->ino < inode->ino)
        link = &(*link)->sibling;
    inode->parent = parent;
    inode->sibling = *link;
    *link = inode;
    tmpfs_times_modified(&parent->times);
}

/* Take @inode out of its parent's list. */
void tmpfs_del_child(tmpfs_inode_t *inode)
{
    tmpfs_inode_t **link;

    if (!inode->parent)
        return;
    tmpfs_times_modified(&inode->parent->times);
    for (link = &inode->parent->children; *link; link = &(*link)->sibling)
    {
        if (*link == inode)
        {
            *link = inode->sibling;
            break;
        }
    }
    inode->parent = NULL;
    inode->sibling = NULL;
}

struct vfs_ops tmpfs_fs_ops = {
    .iops    = &tmpfs_inode_ops,
};

int tmpfs_list_dir(tmpfs_inode_t *inode, struct vfs_dirent *entries,
			  int max_entries)
{
    int count = 0;

    /* Standard "." and ".." first (DT_DIR), then children */
    if (count < max_entries) {
        strncpy(entries[count].name, ".", sizeof(entries[count].name) - 1);
        entries[count].name[sizeof(entries[count].name) - 1] = '\0';
        entries[count].type = DT_DIR;
        count++;
    }
    if (count < max_entries) {
        strncpy(entries[count].name, "..", sizeof(entries[count].name) - 1);
        entries[count].name[sizeof(entries[count].name) - 1] = '\0';
        entries[count].type = DT_DIR;
        count++;
    }

    tmpfs_inode_t *child = inode->children;

    while (child && count < max_entries) {
        strncpy(entries[count].name, child->name, sizeof(entries[count].name) - 1);
        entries[count].name[sizeof(entries[count].name) - 1] = '\0';
        entries[count].type = child->file ? S_DT(child->file->mode) : DT_DIR;
        entries[count].off = child->ino;
        entries[count].ino = child->file ? child->file->ino : child->ino;
        count++;
        child = child->sibling;
    }

    return count;
}

int tmpfs_ireaddir(struct inode *dir, struct vfs_dirent *entries, int max)
{
    tmpfs_inode_t *node = tmpfs_dir_by_ino(dir->i_sb->s_fs_info, dir->i_ino);

    if (!node)
        return -ENOENT;
    if (!node->is_dir)
        return -ENOTDIR;
    return tmpfs_list_dir(node, entries, max);
}

tmpfs_inode_t *tmpfs_child_named(tmpfs_inode_t *dir, const char *name)
{
    tmpfs_inode_t *child;

    for (child = dir->children; child; child = child->sibling)
    {
        if (strcmp(child->name, name) == 0)
            return child;
    }
    return NULL;
}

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
    if (tmpfs_child_named(nparent, new_name))
        return -EEXIST;
    for (up = nparent; up; up = up->parent)
    {
        if (up == node)
            return -EINVAL;
    }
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
