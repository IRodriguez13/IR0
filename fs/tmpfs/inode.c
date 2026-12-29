/* SPDX-License-Identifier: GPL-3.0-only */
/**
 * IR0 Kernel — Core system software
 * Copyright (C) 2026  Iván Rodriguez
 *
 * File: inode.c
 * Description: tmpfs: inodes and their attributes.
 */

#include "tmpfs_internal.h"

/* Inode numbers are unique across mounts; 1 is every mount's root. */
uint32_t tmpfs_new_ino(void)
{
    static atomic_t last_ino = ATOMIC_INIT(TMPFS_ROOT_INO);

    return (uint32_t)atomic_add_return(1, &last_ino);
}

/* A new file or directory: the three times are now. */
tmpfs_inode_t *tmpfs_alloc_inode(tmpfs_data_t *tmpfs)
{
    tmpfs_inode_t *inode;

    if ((uint64_t)atomic64_fetch_add(1, &tmpfs->nr_inodes) >=
        tmpfs->max_inodes)
        goto fail;
    inode = kcalloc(1, sizeof(*inode));
    if (!inode)
        goto fail;
    inode->ino = tmpfs_new_ino();
    tmpfs_times_new(&inode->times);
    return inode;

fail:
    atomic64_add(-1, &tmpfs->nr_inodes);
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

/* Free @inode, in no directory. */
void tmpfs_drop_inode(tmpfs_data_t *tmpfs, tmpfs_inode_t *inode)
{
    tmpfs_xattrs_free(&inode->xattrs);
    kfree(inode);
    atomic64_add(-1, &tmpfs->nr_inodes);
}

/* Free the file and its frames, and uncharge them. */
void tmpfs_file_free(tmpfs_file_t *file)
{
    shmem_pages_destroy(&file->data);
    tmpfs_xattrs_free(&file->xattrs);
    kfree(file);
}

void tmpfs_file_add_nameless(tmpfs_file_t *file)
{
    tmpfs_data_t *tmpfs = file->sb;

    mutex_lock(&tmpfs->lock);
    file->next_nameless = tmpfs->nameless;
    tmpfs->nameless = file;
    mutex_unlock(&tmpfs->lock);
}

/* The nameless file @ino, which is its inode's from now on, or NULL. */
static tmpfs_file_t *tmpfs_file_take_nameless(tmpfs_data_t *tmpfs, ino_t ino)
{
    tmpfs_file_t **link;
    tmpfs_file_t *file;

    mutex_lock(&tmpfs->lock);
    for (link = &tmpfs->nameless; *link && (*link)->ino != ino;
         link = &(*link)->next_nameless)
        ;
    file = *link;
    if (file)
        *link = file->next_nameless;
    mutex_unlock(&tmpfs->lock);
    return file;
}

/*
 * A name of @file went. The last one frees it, unless the VFS still holds
 * it: then tmpfs_ievict() does at the last close (Linux evict()).
 */
void tmpfs_file_unlink(tmpfs_file_t *file)
{
    tmpfs_data_t *tmpfs = file->sb;
    bool last;

    mutex_lock(&tmpfs->lock);
    last = --file->nlink == 0;
    mutex_unlock(&tmpfs->lock);
    if (last && !inode_orphan(tmpfs->vsb, file->ino))
        tmpfs_file_free(file);
}

/* Take the name @inode away, and all below it; the same holds for a directory. */
void tmpfs_free_inode(tmpfs_data_t *tmpfs, tmpfs_inode_t *inode)
{
    tmpfs_del_child(inode);
    while (inode->children)
        tmpfs_free_inode(tmpfs, inode->children);
    if (inode->file)
        tmpfs_file_unlink(inode->file);
    if (inode->file || !inode_orphan(tmpfs->vsb, inode->ino))
        tmpfs_drop_inode(tmpfs, inode);
}

void tmpfs_file_stat(const tmpfs_file_t *file, stat_t *buf)
{
    memset(buf, 0, sizeof(stat_t));
    buf->st_ino = file->ino;
    buf->st_mode = file->mode;
    buf->st_size = (off_t)file->data.size;
    buf->st_nlink = file->nlink;
    buf->st_uid = file->uid;
    buf->st_gid = file->gid;
    tmpfs_times_to_stat(&file->times, buf);
    buf->st_blocks = (blkcnt_t)shmem_pages_count(&file->data) * (TMPFS_PAGE / 512);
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
    buf->st_nlink = 2 + inode->nr_subdirs;
    buf->st_uid = inode->uid;
    buf->st_gid = inode->gid;
    tmpfs_times_to_stat(&inode->times, buf);
}

int tmpfs_istat(struct inode *inode, stat_t *buf)
{
    if (!inode->i_private)
        return -ENOENT;
    if (S_ISDIR(inode->i_mode))
        tmpfs_node_stat(inode->i_private, buf);
    else
        tmpfs_file_stat(inode->i_private, buf);
    return 0;
}

/* i_private: the file or directory, which stays until tmpfs_ievict(). */
int tmpfs_open_inode(struct inode *inode, struct inode *dir, const char *name)
{
    tmpfs_data_t *tmpfs = inode->i_sb->s_fs_info;
    tmpfs_inode_t *node;

    if (dir && !name[0])
    {
        inode->i_private = tmpfs_file_take_nameless(tmpfs, inode->i_ino);
        return inode->i_private ? 0 : -ENOENT;
    }
    node = dir ? tmpfs_child_named(dir->i_private, name) : tmpfs->root;
    if (!node)
        return -ENOENT;
    inode->i_private = node->is_dir ? (void *)node : (void *)node->file;
    return 0;
}

void tmpfs_ievict(struct inode *inode)
{
    tmpfs_data_t *tmpfs = inode->i_sb->s_fs_info;
    tmpfs_file_t *file;

    if (S_ISDIR(inode->i_mode))
    {
        tmpfs_drop_inode(tmpfs, inode->i_private);
        return;
    }
    file = inode->i_private;
    if (!file)
        file = tmpfs_file_take_nameless(tmpfs, inode->i_ino);
    if (file && file->nlink == 0)
        tmpfs_file_free(file);
}

/* What @ia names, and the change time (Linux shmem_setattr()). */
int tmpfs_isetattr(struct inode *inode, const struct iattr *ia)
{
    tmpfs_data_t *tmpfs = inode->i_sb->s_fs_info;
    tmpfs_file_t *file = tmpfs_file_of(inode);
    tmpfs_inode_t *dir = tmpfs_dir_of(inode);

    if (!file && !dir)
        return -ENOENT;
    mutex_lock(&tmpfs->lock);
    if (file)
        tmpfs_apply_attr(&file->mode, &file->uid, &file->gid, &file->times, ia);
    else
        tmpfs_apply_attr(&dir->mode, &dir->uid, &dir->gid, &dir->times, ia);
    if (ia->ia_valid & ATTR_MODE)
        tmpfs_acl_chmod_list(file ? &file->xattrs : &dir->xattrs, ia->ia_mode);
    mutex_unlock(&tmpfs->lock);
    return 0;
}
