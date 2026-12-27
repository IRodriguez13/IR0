/* SPDX-License-Identifier: GPL-3.0-only */
/**
 * IR0 Kernel — Core system software
 * Copyright (C) 2026  Iván Rodriguez
 *
 * File: inode.c
 * Description: tmpfs inodes and the inode operations
 */

#include "tmpfs_internal.h"

void tmpfs_times_new(struct tmpfs_times *t)
{
    t->atime = clock_get_current_time();
    t->mtime = t->atime;
    t->ctime = t->atime;
}

/* The contents changed, and the inode with them. */
void tmpfs_times_modified(struct tmpfs_times *t)
{
    t->mtime = clock_get_current_time();
    t->ctime = t->mtime;
}

void tmpfs_times_to_stat(const struct tmpfs_times *t, stat_t *buf)
{
    buf->st_atime = t->atime;
    buf->st_mtime = t->mtime;
    buf->st_ctime = t->ctime;
}

void tmpfs_dir_hash(tmpfs_inode_t *dir)
{
    tmpfs_inode_t **slot = &tmpfs_dirs[dir->ino % TMPFS_FILE_BUCKETS];

    dir->hnext = *slot;
    *slot = dir;
}

void tmpfs_dir_unhash(tmpfs_inode_t *dir)
{
    tmpfs_inode_t **link = &tmpfs_dirs[dir->ino % TMPFS_FILE_BUCKETS];

    for (; *link; link = &(*link)->hnext)
    {
        if (*link == dir)
        {
            *link = dir->hnext;
            return;
        }
    }
}

/* The directory of mount @tmpfs numbered @ino, or NULL. */
void tmpfs_drop_inode(tmpfs_data_t *tmpfs, tmpfs_inode_t *inode)
{
    if (inode->is_dir)
        tmpfs_dir_unhash(inode);
    tmpfs_xattrs_free(&inode->xattrs);
    kfree(inode);
    if (tmpfs->nr_inodes > 0)
        tmpfs->nr_inodes--;
}

/* Free the frames of pages [first, npages) and uncharge them. */
void tmpfs_file_free(tmpfs_file_t *file)
{
    tmpfs_file_t **link;

    for (link = tmpfs_file_slot(file->ino); *link; link = &(*link)->hnext)
    {
        if (*link == file)
        {
            *link = file->hnext;
            break;
        }
    }
    tmpfs_free_pages_from(file, 0);
    kfree(file->pages);
    tmpfs_xattrs_free(&file->xattrs);
    kfree(file);
}

/*
 * A name of @file went. The last one frees it, unless the VFS still holds
 * it: then tmpfs_ievict() does at the last close (Linux evict()).
 */
void tmpfs_file_unlink(tmpfs_file_t *file)
{
    if (file->nlink > 0)
        file->nlink--;
    if (file->nlink == 0 && !inode_orphan(file->sb->vsb, file->ino))
        tmpfs_file_free(file);
}

void tmpfs_free_inode(tmpfs_data_t *tmpfs, tmpfs_inode_t *inode)
{
    if (!tmpfs || !inode)
        return;
    
    /* Regular-file contents and metadata are shared by hardlinks. */
    if (inode->file)
        tmpfs_file_unlink(inode->file);
    
    tmpfs_del_child(inode);
    
    /* Free children recursively */
    tmpfs_inode_t *child = inode->children;
    while (child)
    {
        tmpfs_inode_t *next = child->sibling;
        tmpfs_free_inode(tmpfs, child);
        child = next;
    }
    
    tmpfs_drop_inode(tmpfs, inode);
}

/*
 * Append @inode to @parent's list. Inode numbers only grow, so the list
 * stays in inode order and readdir can hand out the inode number as a
 * stable position cookie (vfs_dirent.off).
 */
void tmpfs_file_stat(const tmpfs_file_t *file, stat_t *buf)
{
    memset(buf, 0, sizeof(stat_t));
    buf->st_ino = file->ino;
    buf->st_mode = file->mode;
    buf->st_size = file->size;
    buf->st_nlink = file->nlink;
    buf->st_uid = file->uid;
    buf->st_gid = file->gid;
    tmpfs_times_to_stat(&file->times, buf);
    buf->st_blocks = file->nr_frames * (TMPFS_PAGE / 512);
    buf->st_rdev = file->rdev;
}

/* stat of the name @inode: its file, or the directory itself. */
void tmpfs_node_stat(const tmpfs_inode_t *inode, stat_t *buf)
{
    memset(buf, 0, sizeof(stat_t));
    if (inode->file)
    {
        tmpfs_file_stat(inode->file, buf);
        return;
    }
    buf->st_ino = inode->ino;
    buf->st_mode = inode->mode;
    buf->st_size = 0;
    /* "." and the name in the parent, plus the ".." of each subdirectory. */
    buf->st_nlink = 2;
    for (const tmpfs_inode_t *c = inode->children; c; c = c->sibling)
        if (c->is_dir)
            buf->st_nlink++;
    buf->st_uid = inode->uid;
    buf->st_gid = inode->gid;
    tmpfs_times_to_stat(&inode->times, buf);
}

int tmpfs_stat(const char *path, stat_t *buf)
{
    if (!path || !buf)
        return -EINVAL;
    
    tmpfs_inode_t *inode = tmpfs_find_inode(path);
    if (!inode)
        return -ENOENT;
    tmpfs_node_stat(inode, buf);
    return 0;
}

int tmpfs_istat(struct inode *inode, stat_t *buf)
{
    tmpfs_file_t *file = tmpfs_file_by_ino(inode->i_ino);
    tmpfs_inode_t *dir;

    if (!buf)
        return -ENOENT;
    if (file)
    {
        tmpfs_file_stat(file, buf);
        return 0;
    }
    dir = tmpfs_dir_by_ino(inode->i_sb->s_fs_info, inode->i_ino);
    if (!dir)
        return -ENOENT;
    tmpfs_node_stat(dir, buf);
    return 0;
}

/* vfs_inode_ops.lookup: the name @name in directory @dir. */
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

void tmpfs_ievict(struct inode *inode)
{
    tmpfs_file_t *file = tmpfs_file_by_ino(inode->i_ino);

    if (file && file->nlink == 0)
        tmpfs_file_free(file);
}

/*
 * vfs_inode_ops.tmpfile (Linux shmem_tmpfile()): a file in no directory,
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

/* vfs_inode_ops.link: the name @name in @dir for the open file @inode. */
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

int tmpfs_isetattr(struct inode *inode, const struct iattr *ia)
{
    tmpfs_file_t *file = tmpfs_file_by_ino(inode->i_ino);
    tmpfs_inode_t *dir;

    if (file)
    {
        tmpfs_apply_attr(&file->mode, &file->uid, &file->gid, &file->times, ia);
        if (ia->ia_valid & ATTR_MODE)
            tmpfs_acl_chmod_list(&file->xattrs, ia->ia_mode);
        return 0;
    }
    dir = tmpfs_dir_by_ino(inode->i_sb->s_fs_info, inode->i_ino);
    if (!dir)
        return -ENOENT;
    tmpfs_apply_attr(&dir->mode, &dir->uid, &dir->gid, &dir->times, ia);
    if (ia->ia_valid & ATTR_MODE)
        tmpfs_acl_chmod_list(&dir->xattrs, ia->ia_mode);
    return 0;
}

const struct vfs_inode_ops tmpfs_inode_ops = {
    .lookup   = tmpfs_ilookup,
    .stat     = tmpfs_istat,
    .read     = tmpfs_iread,
    .write    = tmpfs_iwrite,
    .truncate = tmpfs_itruncate,
    .fallocate = tmpfs_ifallocate,
    .evict    = tmpfs_ievict,
    .tmpfile  = tmpfs_itmpfile,
    .link     = tmpfs_ilink,
    .setattr  = tmpfs_isetattr,
    .readdir  = tmpfs_ireaddir,
    .create   = tmpfs_icreate,
    .mkdir    = tmpfs_imkdir,
    .unlink   = tmpfs_iunlink,
    .rmdir    = tmpfs_irmdir,
    .rename   = tmpfs_irename,
    .symlink  = tmpfs_isymlink,
    .readlink = tmpfs_ireadlink,
    .mknod    = tmpfs_imknod,
};

