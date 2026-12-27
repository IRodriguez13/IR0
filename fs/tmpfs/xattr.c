/* SPDX-License-Identifier: GPL-3.0-only */
/**
 * IR0 Kernel — Core system software
 * Copyright (C) 2026  Iván Rodriguez
 *
 * File: xattr.c
 * Description: tmpfs mode, owner, times and extended attributes
 */

#include "tmpfs_internal.h"

int tmpfs_chmod(const char *path, mode_t mode)
{
    if (!path)
        return -EINVAL;

    tmpfs_inode_t *inode = tmpfs_find_inode(path);
    if (!inode)
        return -ENOENT;

    if (inode->file)
        inode->file->mode = (uint16_t)(((uint32_t)inode->file->mode & ~07777U) |
                           ((uint32_t)mode & 07777U));
    else
        inode->mode = (uint16_t)(((uint32_t)inode->mode & ~07777U) |
                     ((uint32_t)mode & 07777U));
    tmpfs_acl_chmod(inode, mode);
    (inode->file ? &inode->file->times : &inode->times)->ctime =
        clock_get_current_time();
    return 0;
}

/*
 * tmpfs_utimens - Set the access and modification times, to now when
 * @times is NULL. vfs_utimens() checked who may.
 */
int tmpfs_utimens(const char *path, const struct timespec times[2])
{
    tmpfs_inode_t *inode;
    struct tmpfs_times *t;

    if (!path)
        return -EINVAL;
    inode = tmpfs_find_inode(path);
    if (!inode)
        return -ENOENT;
    t = inode->file ? &inode->file->times : &inode->times;
    t->ctime = clock_get_current_time();
    t->atime = times ? times[0].tv_sec : t->ctime;
    t->mtime = times ? times[1].tv_sec : t->ctime;
    return 0;
}

int tmpfs_acl_apply(tmpfs_inode_t *inode, const char *name,
                           const void *value, size_t size)
{
    mode_t mode;
    int not_equiv = 0;
    int ret;

    if (strcmp(name, XATTR_NAME_POSIX_ACL_DEFAULT) == 0)
    {
        if (!inode->is_dir)
            return -EACCES;
        return posix_acl_xattr_valid(value, size);
    }
    if (strcmp(name, XATTR_NAME_POSIX_ACL_ACCESS) != 0)
        return 0;
    ret = posix_acl_xattr_valid(value, size);
    if (ret != 0)
        return ret;
    mode = inode->file ? inode->file->mode : inode->mode;
    ret = posix_acl_equiv_mode(value, size, &mode, &not_equiv);
    if (ret != 0)
        return ret;
    if (inode->file)
        inode->file->mode = (uint16_t)mode;
    else
        inode->mode = (uint16_t)mode;
    (void)not_equiv;
    return 0;
}

int tmpfs_setxattr(const char *path, const char *name, const void *value,
                          size_t size, int flags)
{
    tmpfs_inode_t *inode;
    struct tmpfs_xattr **slot;
    struct tmpfs_xattr *x;
    int ret;

    if (!path || !name)
        return -EINVAL;
    inode = tmpfs_find_inode(path);
    if (!inode)
        return -ENOENT;
    slot = tmpfs_xattr_slot(inode);
    x = tmpfs_xattr_find(*slot, name);
    if ((flags & XATTR_CREATE) && x)
        return -EEXIST;
    if ((flags & XATTR_REPLACE) && !x)
        return -ENODATA;
    ret = tmpfs_acl_apply(inode, name, value, size);
    if (ret != 0)
        return ret;
    if (!x)
    {
        x = kmalloc(sizeof(*x));
        if (!x)
            return -ENOMEM;
        x->name = kmalloc(strlen(name) + 1);
        if (!x->name)
        {
            kfree(x);
            return -ENOMEM;
        }
        memcpy(x->name, name, strlen(name) + 1);
        x->value = NULL;
        x->size = 0;
        x->next = *slot;
        *slot = x;
    }
    else
    {
        kfree(x->value);
        x->value = NULL;
        x->size = 0;
    }
    if (size)
    {
        x->value = kmalloc(size);
        if (!x->value)
            return -ENOMEM;
        memcpy(x->value, value, size);
        x->size = size;
    }
    (inode->file ? &inode->file->times : &inode->times)->ctime =
        clock_get_current_time();
    return 0;
}

ssize_t tmpfs_getxattr(const char *path, const char *name, void *value,
			      size_t size)
{
    tmpfs_inode_t *inode;
    struct tmpfs_xattr *x;

    if (!path || !name)
        return -EINVAL;
    inode = tmpfs_find_inode(path);
    if (!inode)
        return -ENOENT;
    x = tmpfs_xattr_find(*tmpfs_xattr_slot(inode), name);
    if (!x)
        return -ENODATA;
    if (size == 0)
        return (ssize_t)x->size;
    if (size < x->size)
        return -ERANGE;
    if (x->size && value)
        memcpy(value, x->value, x->size);
    return (ssize_t)x->size;
}

ssize_t tmpfs_listxattr(const char *path, char *list, size_t size)
{
    tmpfs_inode_t *inode;
    struct tmpfs_xattr *x;
    size_t need = 0;
    size_t off = 0;

    if (!path)
        return -EINVAL;
    inode = tmpfs_find_inode(path);
    if (!inode)
        return -ENOENT;
    for (x = *tmpfs_xattr_slot(inode); x; x = x->next)
        need += strlen(x->name) + 1;
    if (size == 0)
        return (ssize_t)need;
    if (size < need)
        return -ERANGE;
    for (x = *tmpfs_xattr_slot(inode); x; x = x->next)
    {
        size_t n = strlen(x->name) + 1;

        memcpy(list + off, x->name, n);
        off += n;
    }
    return (ssize_t)need;
}

int tmpfs_removexattr(const char *path, const char *name)
{
    tmpfs_inode_t *inode;
    struct tmpfs_xattr **slot;
    struct tmpfs_xattr *x;

    if (!path || !name)
        return -EINVAL;
    inode = tmpfs_find_inode(path);
    if (!inode)
        return -ENOENT;
    slot = tmpfs_xattr_slot(inode);
    for (; (x = *slot) != NULL; slot = &x->next)
    {
        if (strcmp(x->name, name) != 0)
            continue;
        *slot = x->next;
        kfree(x->name);
        kfree(x->value);
        kfree(x);
        (inode->file ? &inode->file->times : &inode->times)->ctime =
            clock_get_current_time();
        return 0;
    }
    return -ENODATA;
}

int tmpfs_chown(const char *path, uid_t owner, gid_t group)
{
    if (!path)
        return -EINVAL;

    tmpfs_inode_t *inode = tmpfs_find_inode(path);
    if (!inode)
        return -ENOENT;

    if (inode->file)
    {
        if (owner != (uid_t)-1)
            inode->file->uid = (uint32_t)owner;
        if (group != (gid_t)-1)
            inode->file->gid = (uint32_t)group;
        inode->file->times.ctime = clock_get_current_time();
    }
    else
    {
        if (owner != (uid_t)-1)
            inode->uid = (uint32_t)owner;
        if (group != (gid_t)-1)
            inode->gid = (uint32_t)group;
        inode->times.ctime = clock_get_current_time();
    }
    return 0;
}

/*
 * tmpfs_truncate - Set a regular file's length (Linux shmem_setattr). A
 * longer file reads zeros past the old end without allocating; a shorter
 * one frees whole pages past the new end and zeroes the rest of the last
 * page, so growing it again shows zeros.
 */
void tmpfs_apply_attr(uint16_t *mode, uint32_t *uid, uint32_t *gid,
                             struct tmpfs_times *times, const struct iattr *ia)
{
    if (ia->ia_valid & ATTR_MODE)
        *mode = (uint16_t)(((uint32_t)*mode & ~07777U) | ((uint32_t)ia->ia_mode & 07777U));
    if (ia->ia_valid & ATTR_UID)
        *uid = (uint32_t)ia->ia_uid;
    if (ia->ia_valid & ATTR_GID)
        *gid = (uint32_t)ia->ia_gid;
    times->ctime = clock_get_current_time();
}

