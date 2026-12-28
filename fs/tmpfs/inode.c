/* SPDX-License-Identifier: GPL-3.0-only */
/**
 * IR0 Kernel — Core system software
 * Copyright (C) 2026  Iván Rodriguez
 *
 * File: inode.c
 * Description: tmpfs: inodes and their attributes.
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

/* i_private: the file, which stays until tmpfs_ievict(); NULL: a directory. */
int tmpfs_open_inode(struct inode *inode, struct inode *dir, const char *name)
{
    (void)dir;
    (void)name;
    inode->i_private = tmpfs_file_by_ino(inode->i_ino);
    return 0;
}

void tmpfs_ievict(struct inode *inode)
{
    tmpfs_file_t *file = tmpfs_file_by_ino(inode->i_ino);

    if (file && file->nlink == 0)
        tmpfs_file_free(file);
}

/* What @ia names, and the change time (Linux shmem_setattr()). */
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
