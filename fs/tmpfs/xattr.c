/* SPDX-License-Identifier: GPL-3.0-only */
/**
 * IR0 Kernel — Core system software
 * Copyright (C) 2026  Iván Rodriguez
 *
 * File: xattr.c
 * Description: tmpfs: extended attributes and ACLs.
 */

#include "tmpfs_internal.h"

/* What the attribute operations change of one file, whatever keeps it. */
struct tmpfs_attrs
{
    struct tmpfs_xattr **xattrs;
    struct tmpfs_times *times;
    uint16_t *mode;
    bool is_dir;
};

void tmpfs_apply_attr(uint16_t *mode, uint32_t *uid, uint32_t *gid,
                             struct tmpfs_times *times, const struct iattr *ia)
{
    if (ia->ia_valid & ATTR_MODE)
        *mode = (uint16_t)(((uint32_t)*mode & ~07777U) | ((uint32_t)ia->ia_mode & 07777U));
    if (ia->ia_valid & ATTR_UID)
        *uid = (uint32_t)ia->ia_uid;
    if (ia->ia_valid & ATTR_GID)
        *gid = (uint32_t)ia->ia_gid;
    if (ia->ia_valid & ATTR_ATIME)
        times->atime = ia->ia_atime.tv_sec;
    if (ia->ia_valid & ATTR_MTIME)
        times->mtime = ia->ia_mtime.tv_sec;
    times->ctime = clock_get_current_time();
}

/* The attributes of @inode, to be used with tmpfs_data.lock held. */
static int tmpfs_attrs_of(struct inode *inode, struct tmpfs_attrs *a)
{
    tmpfs_file_t *file = tmpfs_file_of(inode);
    tmpfs_inode_t *dir = tmpfs_dir_of(inode);

    if (file)
        *a = (struct tmpfs_attrs){ &file->xattrs, &file->times, &file->mode, false };
    else if (dir)
        *a = (struct tmpfs_attrs){ &dir->xattrs, &dir->times, &dir->mode, true };
    return file || dir ? 0 : -ENOENT;
}

static struct mutex *tmpfs_attr_lock(const struct inode *inode)
{
    tmpfs_data_t *tmpfs = inode->i_sb->s_fs_info;

    return &tmpfs->lock;
}

/* An ACL is checked, and the access one sets the mode it is equal to. */
static int tmpfs_acl_apply(const struct tmpfs_attrs *a, const char *name,
                           const void *value, size_t size)
{
    mode_t mode = *a->mode;
    int not_equiv = 0;
    int ret;

    if (strcmp(name, XATTR_NAME_POSIX_ACL_DEFAULT) == 0)
        return a->is_dir ? posix_acl_xattr_valid(value, size) : -EACCES;
    if (strcmp(name, XATTR_NAME_POSIX_ACL_ACCESS) != 0)
        return 0;
    ret = posix_acl_xattr_valid(value, size);
    if (ret == 0)
        ret = posix_acl_equiv_mode(value, size, &mode, &not_equiv);
    if (ret == 0)
        *a->mode = (uint16_t)mode;
    return ret;
}

static struct tmpfs_xattr *tmpfs_xattr_new(const char *name)
{
    struct tmpfs_xattr *x = kmalloc(sizeof(*x));

    if (!x)
        return NULL;
    memset(x, 0, sizeof(*x));
    x->name = kmalloc(strlen(name) + 1);
    if (!x->name)
    {
        kfree(x);
        return NULL;
    }
    memcpy(x->name, name, strlen(name) + 1);
    return x;
}

static int __tmpfs_setxattr(struct inode *inode, const char *name, const void *value,
                    size_t size, int flags)
{
    struct tmpfs_attrs a;
    struct tmpfs_xattr *x;
    struct tmpfs_xattr *made = NULL;
    void *copy = NULL;
    int ret = tmpfs_attrs_of(inode, &a);

    if (ret != 0)
        return ret;
    x = tmpfs_xattr_find(*a.xattrs, name);
    if ((flags & XATTR_CREATE) && x)
        return -EEXIST;
    if ((flags & XATTR_REPLACE) && !x)
        return -ENODATA;
    /* All the memory first: a failure leaves the old value. */
    if (size)
    {
        copy = kmalloc(size);
        if (!copy)
            return -ENOMEM;
        memcpy(copy, value, size);
    }
    if (!x)
        x = made = tmpfs_xattr_new(name);
    ret = x ? tmpfs_acl_apply(&a, name, value, size) : -ENOMEM;
    if (ret != 0)
    {
        kfree(copy);
        if (made)
            kfree(made->name);
        kfree(made);
        return ret;
    }
    if (made)
    {
        made->next = *a.xattrs;
        *a.xattrs = made;
    }
    kfree(x->value);
    x->value = copy;
    x->size = size;
    a.times->ctime = clock_get_current_time();
    return 0;
}

int tmpfs_isetxattr(struct inode *inode, const char *name, const void *value,
                    size_t size, int flags)
{
    int ret;

    mutex_lock(tmpfs_attr_lock(inode));
    ret = __tmpfs_setxattr(inode, name, value, size, flags);
    mutex_unlock(tmpfs_attr_lock(inode));
    return ret;
}

static ssize_t __tmpfs_getxattr(struct inode *inode, const char *name, void *value,
                        size_t size)
{
    struct tmpfs_attrs a;
    struct tmpfs_xattr *x;
    int ret = tmpfs_attrs_of(inode, &a);

    if (ret != 0)
        return ret;
    x = tmpfs_xattr_find(*a.xattrs, name);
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

ssize_t tmpfs_igetxattr(struct inode *inode, const char *name, void *value,
                        size_t size)
{
    struct tmpfs_attrs a;
    ssize_t ret;

    /* Every permission check asks for an ACL, and few files have one. */
    if (tmpfs_attrs_of(inode, &a) == 0 && !*a.xattrs)
        return -ENODATA;

    mutex_lock(tmpfs_attr_lock(inode));
    ret = __tmpfs_getxattr(inode, name, value, size);
    mutex_unlock(tmpfs_attr_lock(inode));
    return ret;
}

static ssize_t __tmpfs_listxattr(struct inode *inode, char *list, size_t size)
{
    struct tmpfs_attrs a;
    struct tmpfs_xattr *x;
    size_t need = 0;
    size_t off = 0;
    int ret = tmpfs_attrs_of(inode, &a);

    if (ret != 0)
        return ret;
    for (x = *a.xattrs; x; x = x->next)
        need += strlen(x->name) + 1;
    if (size == 0)
        return (ssize_t)need;
    if (size < need)
        return -ERANGE;
    for (x = *a.xattrs; x; x = x->next)
    {
        size_t n = strlen(x->name) + 1;

        memcpy(list + off, x->name, n);
        off += n;
    }
    return (ssize_t)need;
}

ssize_t tmpfs_ilistxattr(struct inode *inode, char *list, size_t size)
{
    ssize_t ret;

    mutex_lock(tmpfs_attr_lock(inode));
    ret = __tmpfs_listxattr(inode, list, size);
    mutex_unlock(tmpfs_attr_lock(inode));
    return ret;
}

static int __tmpfs_removexattr(struct inode *inode, const char *name)
{
    struct tmpfs_attrs a;
    struct tmpfs_xattr **slot;
    struct tmpfs_xattr *x;
    int ret = tmpfs_attrs_of(inode, &a);

    if (ret != 0)
        return ret;
    for (slot = a.xattrs; (x = *slot) != NULL; slot = &x->next)
    {
        if (strcmp(x->name, name) != 0)
            continue;
        *slot = x->next;
        kfree(x->name);
        kfree(x->value);
        kfree(x);
        a.times->ctime = clock_get_current_time();
        return 0;
    }
    return -ENODATA;
}

int tmpfs_iremovexattr(struct inode *inode, const char *name)
{
    int ret;

    mutex_lock(tmpfs_attr_lock(inode));
    ret = __tmpfs_removexattr(inode, name);
    mutex_unlock(tmpfs_attr_lock(inode));
    return ret;
}
