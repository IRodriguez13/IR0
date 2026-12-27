/**
 * IR0 Kernel — Core system software
 * Copyright (C) 2026  Iván Rodriguez
 *
 * This file is part of the IR0 Operating System.
 * Distributed under the terms of the GNU General Public License v3.0.
 * See the LICENSE file in the project root for full license information.
 *
 * File: vfs_namei.c
 * Description: VFS path walk over the dentry cache and the path
 *              operations — stat, mkdir, unlink, link, symlink,
 *              readlink, rename, rmdir, readdir, chown, chmod, truncate
 *              and utimens.
 */

/* SPDX-License-Identifier: GPL-3.0-only */

#include "vfs.h"
#include <ir0/capability.h>
#include <ir0/path.h>
#include <ir0/kmem.h>
#include <ir0/chmod.h>
#include <ir0/clock.h>
#include <ir0/cred.h>
#include <ir0/dcache.h>
#include <ir0/filemap.h>
#include <ir0/fs_struct.h>
#include <ir0/fsnotify.h>
#include <ir0/inode.h>
#include <ir0/process.h>
#include <ir0/signals.h>
#include <ir0/utimens.h>
#include <string.h>
#include "vfs_internal.h"

/* ------------------------------------------------------------------ */
/*  Path walk                                                          */
/* ------------------------------------------------------------------ */

/*
 * The walk's buffers: names up to PATH_MAX (Linux getname()) would not fit
 * on the kernel stack, so they live on the heap for one walk. @path is
 * nd->path and lives until vfs_path_release().
 */
struct nd_walk
{
    char path[VFS_PATH_MAX];
    /* The components still to walk: the name, then symlink bodies. */
    char todo[VFS_PATH_MAX];
    char target[VFS_PATH_MAX];
    /* The calling task's root (chroot) as a name, "" for "/". */
    char root[VFS_PATH_MAX];
    unsigned short plen[NAMEI_DEPTH];
    struct dentry *stack[NAMEI_DEPTH];
};

/* The current directory of the walk. */
static struct dentry *nd_top(const struct nameidata *nd)
{
    return nd->w->stack[nd->depth - 1];
}

/* Enter @d (its reference is taken over) as the new current directory. */
static int nd_push(struct nameidata *nd, struct dentry *d)
{
    if (nd->depth >= NAMEI_DEPTH)
    {
        dput(d);
        return -ENAMETOOLONG;
    }
    nd->w->plen[nd->depth] = (unsigned short)strlen(nd->path);
    nd->w->stack[nd->depth++] = d;
    return 0;
}

/*
 * The calling process's root (chroot) as a global path, or NULL when it
 * is "/": absolute symlink targets start there and ".." stops there.
 */
static const char *nd_proc_root(const struct nameidata *nd)
{
    return nd->w->root[0] ? nd->w->root : NULL;
}

/* Back to the directory the current one was entered from. */
static void nd_pop(struct nameidata *nd)
{
    if (nd->depth <= 1)
        return;
    dput(nd->w->stack[--nd->depth]);
    nd->path[nd->w->plen[nd->depth - 1]] = '\0';
}

/* "..": nd_pop(), except that ".." of the process root is the root. */
static void nd_dotdot(struct nameidata *nd)
{
    const char *root = nd_proc_root(nd);

    if (root && strcmp(nd->path, root) == 0)
        return;
    nd_pop(nd);
}

static int nd_append(struct nameidata *nd, const char *name, size_t len)
{
    size_t plen = strlen(nd->path);

    if (plen + 1 + len >= VFS_PATH_MAX)
        return -ENAMETOOLONG;
    nd->path[plen] = '/';
    memcpy(nd->path + plen + 1, name, len);
    nd->path[plen + 1 + len] = '\0';
    return 0;
}

/* Linux may_lookup(): search permission on the current directory. */
static int nd_may_lookup(struct nameidata *nd)
{
    const struct ir0_task_cred *cred = ir0_current_cred();
    struct inode *dir = nd_top(nd)->d_inode;
    stat_t st;
    int ret;

    if (!(nd->flags & LOOKUP_PERM) || !cred || capable(CAP_DAC_READ_SEARCH))
        return 0;
    ret = inode_stat(dir, &st);
    if (ret != 0)
        return ret;
    return inode_permission(nd->path, cred, &st, ACCESS_EXEC) != 0 ? -EACCES : 0;
}

/*
 * The child @name of the current directory, whose path is nd->path: from
 * the dentry cache, else from the filesystem's lookup, then cached.
 */
static int nd_lookup(struct nameidata *nd, const char *name, size_t len,
                     struct dentry **out)
{
    struct dentry *dir = nd_top(nd);
    struct super_block *sb = dir->d_sb;
    char cname[VFS_NAME_MAX + 1];
    char *backend;
    struct inode *inode = NULL;
    struct dentry *d;
    stat_t st;
    int ret;

    d = d_lookup(dir, name, len);
    if (d)
    {
        *out = d;
        return 0;
    }
    if (nd->flags & LOOKUP_CACHED)
        return -EAGAIN;
    if (len > VFS_NAME_MAX)
        return -ENAMETOOLONG;
    memcpy(cname, name, len);
    cname[len] = '\0';
    memset(&st, 0, sizeof(st));
    ret = sb->s_op->iops->lookup(dir->d_inode, cname, &st);
    if (ret == 0)
    {
        backend = kmalloc(VFS_PATH_MAX);
        if (!backend)
            return -ENOMEM;
        ret = vfs_backend_path(sb->s_op, nd->path, backend, VFS_PATH_MAX);
        if (ret == 0)
        {
            inode = iget(sb, backend, &st);
            if (!inode)
                ret = -ENOMEM;
        }
        kfree(backend);
        if (ret != 0)
            return ret;
    }
    else if (ret != -ENOENT)
    {
        return ret;
    }
    d = d_add(dir, name, len, inode);
    if (!d)
        return -ENOMEM;
    *out = d;
    return 0;
}

/*
 * Replace the walk's remaining components, @rest (inside w->todo), with the
 * symlink body w->target followed by @rest; an absolute target starts again
 * from the process root (Linux nd_jump_root(): the chroot, not the global
 * "/").
 */
static int nd_splice(struct nameidata *nd, const char *rest)
{
    char *todo = nd->w->todo;
    const char *target = nd->w->target;
    const char *root = target[0] == '/' ? nd_proc_root(nd) : NULL;
    size_t olen = root ? strlen(root) : 0;
    size_t tlen = strlen(target);
    size_t rlen = strlen(rest);
    /* A separator only before a rest: "target/" would name a directory. */
    size_t sep = rlen ? 1 : 0;
    size_t len = olen + tlen + sep + rlen;

    if (tlen == 0)
        return -ENOENT;
    if (len >= VFS_PATH_MAX)
        return -ENAMETOOLONG;
    memmove(todo + olen + tlen + sep, rest, rlen + 1);
    memcpy(todo, root ? root : "", olen);
    memcpy(todo + olen, target, tlen);
    if (sep)
        todo[olen + tlen] = '/';
    if (target[0] == '/')
    {
        while (nd->depth > 1)
            nd_pop(nd);
    }
    return 0;
}

int vfs_path_walk(const char *path, unsigned int flags, struct nameidata *nd)
{
    char *todo;
    char *target;
    struct vfs_mount *m;
    const char *p;
    int ret = 0;

    nd->path = NULL;
    nd->last[0] = '\0';
    nd->dentry = NULL;
    nd->flags = flags;
    nd->links = 0;
    nd->depth = 0;
    nd->w = NULL;
    /* Like the mount table: a relative name is on no filesystem. */
    if (!path || path[0] != '/')
        return -ENODEV;
    if (strlen(path) >= VFS_PATH_MAX)
        return -ENAMETOOLONG;
    nd->w = kmalloc(sizeof(*nd->w));
    if (!nd->w)
        return -ENOMEM;
    nd->path = nd->w->path;
    todo = nd->w->todo;
    target = nd->w->target;
    memcpy(todo, path, strlen(path) + 1);
    if (fs_root_name(nd->w->root, VFS_PATH_MAX) <= 1)
        nd->w->root[0] = '\0';

    vfs_fs_op_acquire();
    m = vfs_mount_at("/", 1);
    if (!m || !m->mnt_root)
    {
        ret = -ENODEV;
        goto out;
    }
    ret = nd_push(nd, dget(m->mnt_root));
    if (ret != 0)
        goto out;

    p = todo;
    for (;;)
    {
        const char *name;
        const char *end;
        size_t len;
        int is_last;
        int slash;
        struct dentry *child;
        struct inode *inode;

        while (*p == '/')
            p++;
        if (*p == '\0')
        {
            /* The walk ended on a directory ("/" or a trailing ".."). */
            if (!(flags & LOOKUP_PARENT))
            {
                nd->dentry = nd_top(nd);
                nd->depth--;
            }
            break;
        }
        name = p;
        end = p;
        while (*end && *end != '/')
            end++;
        len = (size_t)(end - name);
        p = end;
        while (*p == '/')
            p++;
        is_last = *p == '\0';
        /* "name/" must be a directory, so a symlink there is followed. */
        slash = is_last && *end == '/' && !(flags & LOOKUP_PARENT);

        /* An existing directory can be the last one before a name. */
        ret = nd_may_lookup(nd);
        if (ret != 0)
            goto out;
        if (len == 1 && name[0] == '.')
            continue;
        if (len == 2 && name[0] == '.' && name[1] == '.')
        {
            nd_dotdot(nd);
            continue;
        }
        if (is_last && (flags & LOOKUP_PARENT))
        {
            if (len > VFS_NAME_MAX)
            {
                ret = -ENAMETOOLONG;
                goto out;
            }
            memcpy(nd->last, name, len);
            nd->last[len] = '\0';
            break;
        }

        ret = nd_append(nd, name, len);
        if (ret != 0)
            goto out;
        m = vfs_mount_at(nd->path, strlen(nd->path));
        if (m)
        {
            /* A mount point: the walk goes on in the mounted filesystem. */
            if (!m->mnt_root)
            {
                ret = -ENODEV;
                goto out;
            }
            m->mnt_expiry_mark = 0;
            child = dget(m->mnt_root);
        }
        else
        {
            ret = nd_lookup(nd, name, len, &child);
            if (ret != 0)
                goto out;
        }

        inode = child->d_inode;
        if (inode && S_ISLNK(inode->i_mode) &&
            (!is_last || slash || (flags & LOOKUP_FOLLOW)))
        {
            struct vfs_ops *ops = child->d_sb->s_op;

            if (++nd->links > VFS_MAXSYMLINKS)
            {
                dput(child);
                ret = -ELOOP;
                goto out;
            }
            if (inode && ops->iops && ops->iops->readlink)
                ret = ops->iops->readlink(inode, target, VFS_PATH_MAX);
            else
                ret = ops->readlink
                          ? vfs_ops_readlink(ops, nd->path, target,
                                             VFS_PATH_MAX)
                          : -EINVAL;
            if (ret >= VFS_PATH_MAX)
                ret = -ENAMETOOLONG;
            else if (ret > 0)
                ret = 0;
            dput(child);
            nd->path[nd->w->plen[nd->depth - 1]] = '\0';
            /* The target keeps the trailing slash: it too is a directory. */
            if (ret == 0)
                ret = nd_splice(nd, slash ? end : p);
            if (ret != 0)
                goto out;
            p = todo;
            continue;
        }
        if (is_last)
        {
            nd->dentry = child;
            if (!inode)
                ret = -ENOENT;
            else if (slash && !S_ISDIR(inode->i_mode))
                ret = -ENOTDIR;
            break;
        }
        if (!inode)
        {
            dput(child);
            ret = -ENOENT;
            goto out;
        }
        if (!S_ISDIR(inode->i_mode))
        {
            dput(child);
            ret = -ENOTDIR;
            goto out;
        }
        ret = nd_push(nd, child);
        if (ret != 0)
            goto out;
    }

out:
    while (nd->depth > 0)
    {
        struct dentry *d = nd->w->stack[--nd->depth];

        /* LOOKUP_PARENT keeps the last directory as the result. */
        if ((flags & LOOKUP_PARENT) && !nd->dentry && ret == 0)
            nd->dentry = d;
        else
            dput(d);
    }
    if (nd->path[0] == '\0')
        strcpy(nd->path, "/");
    vfs_fs_op_release();
    return ret;
}

void vfs_path_release(struct nameidata *nd)
{
    dput(nd->dentry);
    nd->dentry = NULL;
    kfree(nd->w);
    nd->w = NULL;
    nd->path = NULL;
}

int kern_path(const char *path, struct path *out)
{
    struct nameidata nd;
    int ret;

    out->mnt = NULL;
    out->dentry = NULL;
    /* The mount is found under the same lock as the walk that entered it. */
    vfs_fs_op_acquire();
    ret = vfs_path_walk(path, LOOKUP_FOLLOW, &nd);
    if (ret == 0)
    {
        out->dentry = nd.dentry;
        nd.dentry = NULL;
        out->mnt = mntget(vfs_find_mount(nd.path));
    }
    vfs_fs_op_release();
    vfs_path_release(&nd);
    return ret;
}

int vfs_path_join_last(const struct nameidata *nd, char *out, size_t out_sz)
{
    size_t plen = strlen(nd->path);
    size_t llen = strlen(nd->last);
    size_t sep = (llen && strcmp(nd->path, "/") != 0) ? 1 : 0;

    if (plen + sep + llen + 1 > out_sz)
        return -ENAMETOOLONG;
    memcpy(out, nd->path, plen);
    if (sep)
        out[plen] = '/';
    memcpy(out + plen + sep, nd->last, llen + 1);
    return 0;
}

int vfs_resolve_dirs(const char *path, char *out, size_t out_sz)
{
    vfs_op_t op __free(vfs_op) = vfs_op_begin();
    struct nameidata nd;
    int ret = vfs_path_walk(path, LOOKUP_PARENT, &nd);


    if (ret == 0)
        ret = vfs_path_join_last(&nd, out, out_sz);
    vfs_path_release(&nd);
    if (ret != 0 && path)
    {
        /* The caller's own walk reports the error; never a cut name. */
        if (strlen(path) >= out_sz)
            return -ENAMETOOLONG;
        memcpy(out, path, strlen(path) + 1);
    }
    return 0;
}

int vfs_follow_symlinks(char *path, size_t size)
{
    vfs_op_t op __free(vfs_op) = vfs_op_begin();
    struct nameidata nd;
    int ret = vfs_path_walk(path, LOOKUP_FOLLOW, &nd);

    if (ret == 0 || (ret == -ENOENT && nd.dentry))
    {
        ret = 0;
        if (strlen(nd.path) >= size)
            ret = -ENAMETOOLONG;
        else
            memcpy(path, nd.path, strlen(nd.path) + 1);
    }
    else if (ret != -ELOOP && ret != -ENAMETOOLONG)
    {
        ret = 0;
    }
    vfs_path_release(&nd);
    return ret;
}

void vfs_dcache_invalidate(const char *path)
{
    struct nameidata nd;
    struct dentry *d;

    if (vfs_path_walk(path, LOOKUP_PARENT | LOOKUP_CACHED, &nd) == 0 &&
        nd.dentry && nd.last[0])
    {
        d = d_lookup(nd.dentry, nd.last, strlen(nd.last));
        d_drop_tree(d);
        dput(d);
    }
    vfs_path_release(&nd);
}


/* ------------------------------------------------------------------ */
/*  Path operations                                                    */
/* ------------------------------------------------------------------ */

int vfs_stat(const char *path, stat_t *buf)
{
    vfs_op_t op __free(vfs_op) = vfs_op_begin();
    struct nameidata nd;
    int ret;

    if (!path || !buf)
        return -EINVAL;
    ret = vfs_validate_path(path);
    if (ret != 0)
        return ret;
    memset(buf, 0, sizeof(*buf));
    ret = vfs_path_walk(path, 0, &nd);
    if (ret == 0)
        ret = inode_stat(nd.dentry->d_inode, buf);
    vfs_path_release(&nd);
    return ret;
}

int vfs_lookup_inode(const char *path, struct inode **out)
{
    struct nameidata nd;
    int ret;

    *out = NULL;
    ret = vfs_validate_path(path);
    if (ret != 0)
        return ret;
    vfs_fs_op_acquire();
    ret = vfs_path_walk(path, 0, &nd);
    if (ret == 0)
    {
        *out = nd.dentry->d_inode;
        ihold(*out);
    }
    vfs_path_release(&nd);
    vfs_fs_op_release();
    return ret;
}

/*
 * may_create - Linux fs/namei.c may_create(): may the caller add the name
 * @path? A new name changes the parent directory: it needs search on
 * every directory on the way and write and search on the parent, which
 * must exist (ENOENT) and be a directory (ENOTDIR). The caller has
 * checked that the name is free: in Linux EEXIST comes first.
 */
int vfs_permission(const char *path, int access,
                   const struct ir0_task_cred *cred)
{
    vfs_op_t op __free(vfs_op) = vfs_op_begin();
    stat_t st;
    int ret;

    if (!path || !cred)
        return -EFAULT;
    ret = vfs_stat(path, &st);
    if (ret != 0 || access == 0)
        return ret;
    return inode_permission(path, cred, &st, access) != 0 ? -EACCES : 0;
}

int may_create(const char *path)
{
    vfs_op_t op __free(vfs_op) = vfs_op_begin();
    const struct ir0_task_cred *cred = ir0_current_cred();
    char *parent __free(kfree) = kmalloc(VFS_PATH_MAX);
    if (!parent)
        return -ENOMEM;
    stat_t dir;
    int ret;

    if (!cred)
        return -ESRCH;
    ret = vfs_check_dir_traverse(path);
    if (ret != 0)
        return ret;
    ret = vfs_parent_dir(path, parent, VFS_PATH_MAX);
    if (ret != 0)
        return ret;
    ret = vfs_stat(parent, &dir);
    if (ret != 0)
        return ret;
    if ((dir.st_mode & S_IFMT) != 0 && !S_ISDIR(dir.st_mode))
        return -ENOTDIR;
    if (generic_permission(cred, &dir, ACCESS_WRITE | ACCESS_EXEC) != 0)
        return -EACCES;
    return 0;
}

int vfs_mkdir(const char *path, int mode)
{
    vfs_op_t op __free(vfs_op) = vfs_op_begin();
    char *rpath __free(kfree) = kmalloc(VFS_PATH_MAX);
    if (!rpath)
        return -ENOMEM;
    int ret = vfs_validate_path(path);
    if (ret != 0) return ret;
    vfs_resolve_dirs(path, rpath, VFS_PATH_MAX);
    path = rpath;
    if (!ir0_current_cred())
        return -ESRCH;
    if (vfs_mount_is_readonly(path))
        return -EROFS;

    char *parent __free(kfree) = kmalloc(VFS_PATH_MAX);
    if (!parent)
        return -ENOMEM;
    stat_t st;
    ret = vfs_lookup_parent(path, parent, VFS_PATH_MAX);
    if (ret != 0)
        return ret;

    if (strcmp(path, "/") == 0)
        return -EEXIST;

    if (vfs_stat(path, &st) == 0 && (st.st_mode & S_IFMT) != 0)
        return -EEXIST;

    ret = may_create(path);
    if (ret != 0)
        return ret;

    struct vfs_ops *ops = vfs_ops_for_path(path);
    if (!ops)
        return -ENOSYS;
    {
        struct nameidata nd;
        int used = 0;

        ret = vfs_path_walk(path, LOOKUP_PARENT, &nd);
        if (ret == 0 && nd.dentry && nd.dentry->d_inode && nd.last[0])
        {
            ret = inode_mkdir(nd.dentry->d_inode, nd.last, (mode_t)mode);
            used = ret != -ENOSYS;
        }
        vfs_path_release(&nd);
        if (used)
        {
            if (ret != 0)
                return ret;
            vfs_dcache_invalidate(path);
            fsnotify_create(path);
            return vfs_init_owner(ops, path);
        }
    }
    if (!ops->mkdir)
        return -ENOSYS;
    ret = vfs_ops_mkdir(ops, path, (mode_t)mode);
    if (ret != 0)
        return ret;
    return vfs_init_owner(ops, path);
}

/*
 * may_delete - Linux fs/namei.c may_delete(): may the caller remove the
 * name @path, which refers to @victim? Removing a name changes the parent
 * directory, never the victim: it needs search on every directory on the
 * way and write and search on the parent. In a sticky (+t) parent only
 * the owner of the victim, the owner of the parent or CAP_FOWNER may remove
 * it (check_sticky(), EPERM). Last, @victim must be a directory when @isdir
 * is set (ENOTDIR) and must not be one otherwise (EISDIR).
 */
int may_delete(const char *path, const stat_t *victim, bool isdir)
{
    vfs_op_t op __free(vfs_op) = vfs_op_begin();
    const struct ir0_task_cred *cred = ir0_current_cred();
    char *parent __free(kfree) = kmalloc(VFS_PATH_MAX);
    if (!parent)
        return -ENOMEM;
    stat_t dir;
    int ret;

    if (!cred)
        return -ESRCH;
    ret = vfs_check_dir_traverse(path);
    if (ret != 0)
        return ret;
    ret = vfs_parent_dir(path, parent, VFS_PATH_MAX);
    if (ret != 0)
        return ret;
    ret = vfs_stat(parent, &dir);
    if (ret != 0)
        return ret;
    if (generic_permission(cred, &dir, ACCESS_WRITE | ACCESS_EXEC) != 0)
        return -EACCES;
    if ((dir.st_mode & S_ISVTX) && cred->euid != dir.st_uid &&
        !inode_owner_or_capable(cred, victim->st_uid))
        return -EPERM;
    if (isdir && !S_ISDIR(victim->st_mode))
        return -ENOTDIR;
    if (!isdir && S_ISDIR(victim->st_mode))
        return -EISDIR;
    return 0;
}

int vfs_unlink(const char *path)
{
    vfs_op_t op __free(vfs_op) = vfs_op_begin();
    char *rpath __free(kfree) = kmalloc(VFS_PATH_MAX);
    if (!rpath)
        return -ENOMEM;
    int ret = vfs_validate_path(path);
    if (ret != 0) return ret;
    /* "name/" is a directory or ENOTDIR; unlink never removes one. */
    if (path[1] != '\0' && path[strlen(path) - 1] == '/')
    {
        stat_t dir;

        ret = vfs_stat(path, &dir);
        return ret ? ret : -EISDIR;
    }
    vfs_resolve_dirs(path, rpath, VFS_PATH_MAX);
    path = rpath;
    if (!ir0_current_cred())
        return -ESRCH;
    if (vfs_mount_is_readonly(path))
        return -EROFS;
    if (strcmp(path, "/") == 0)
        return -EPERM;
    /* An active swap file stays named until swapoff (Linux ETXTBSY). */
    if (ir0_swap_path_busy(path))
        return -ETXTBSY;

    stat_t st;
    /* ENOTDIR for a file on the way, ENOENT for a missing name. */
    int stat_err = vfs_stat(path, &st);
    if (stat_err != 0)
        return stat_err;

    ret = may_delete(path, &st, false);
    if (ret != 0)
        return ret;

    struct vfs_ops *ops = vfs_ops_for_path(path);
    if (!ops)
        return -ENOSYS;
    {
        struct nameidata nd;
        struct fsnotify_obj obj;
        int used = 0;

        fsnotify_prepare(path, &obj);
        ret = vfs_path_walk(path, LOOKUP_PARENT, &nd);
        if (ret == 0 && nd.dentry && nd.dentry->d_inode && nd.last[0])
        {
            ret = inode_unlink(nd.dentry->d_inode, nd.last);
            used = ret != -ENOSYS;
        }
        vfs_path_release(&nd);
        if (used)
        {
            if (ret == 0)
            {
                vfs_dcache_invalidate(path);
                fsnotify_remove(path, &obj);
            }
            return ret;
        }
    }
    if (!ops->unlink)
        return -ENOSYS;
    return vfs_ops_unlink(ops, path);
}

int vfs_link(const char *oldpath, const char *newpath)
{
    vfs_op_t op __free(vfs_op) = vfs_op_begin();
    char *rold __free(kfree) = kmalloc(VFS_PATH_MAX);
    if (!rold)
        return -ENOMEM;
    char *rnew __free(kfree) = kmalloc(VFS_PATH_MAX);
    if (!rnew)
        return -ENOMEM;
    int ret = vfs_validate_path(oldpath);
    if (ret != 0) return ret;
    ret = vfs_validate_path(newpath);
    if (ret != 0) return ret;
    vfs_resolve_dirs(oldpath, rold, VFS_PATH_MAX);
    vfs_resolve_dirs(newpath, rnew, VFS_PATH_MAX);
    oldpath = rold;
    newpath = rnew;
    if (!ir0_current_cred())
        return -ESRCH;

    stat_t st;
    /* ENOTDIR for a file on the way, ENOENT for a missing name. */
    int stat_err = vfs_stat(oldpath, &st);
    if (stat_err != 0)
        return stat_err;
    if (generic_permission(ir0_current_cred(), &st, ACCESS_READ) != 0)
        return -EACCES;

    if (vfs_stat(newpath, &st) == 0)
        return -EEXIST;
    ret = may_create(newpath);
    if (ret != 0)
        return ret;

    struct vfs_ops *ops = vfs_ops_for_path(oldpath);
    if (!ops || !ops->link)
        return -ENOSYS;
    return vfs_ops_link(ops, oldpath, newpath);
}

int vfs_link_inode(struct inode *inode, const char *newpath)
{
    char *rnew __free(kfree) = kmalloc(VFS_PATH_MAX);
    if (!rnew)
        return -ENOMEM;
    const struct vfs_inode_ops *iops;
    struct nameidata nd;
    stat_t st;
    int ret;

    if (!inode)
        return -EBADF;
    ret = vfs_validate_path(newpath);
    if (ret == 0)
        ret = vfs_resolve_dirs(newpath, rnew, VFS_PATH_MAX);
    if (ret != 0)
        return ret;
    if (S_ISDIR(inode->i_mode))
        return -EPERM;
    if (vfs_stat(rnew, &st) == 0)
        return -EEXIST;
    ret = may_create(rnew);
    if (ret != 0)
        return ret;
    if (vfs_mount_is_readonly(rnew))
        return -EROFS;

    iops = inode->i_sb->s_op->iops;
    vfs_fs_op_acquire();
    ret = vfs_path_walk(rnew, LOOKUP_PARENT, &nd);
    if (ret == 0 && nd.dentry->d_sb != inode->i_sb)
        ret = -EXDEV;
    if (ret == 0 && !iops->link)
        ret = -EPERM;
    if (ret == 0)
        ret = inode_stat(inode, &st);
    /* Linux: a file that lost its last name stays nameless. */
    if (ret == 0 && st.st_nlink == 0 && !(inode->i_state & I_LINKABLE))
        ret = -ENOENT;
    if (ret == 0)
        ret = iops->link(inode, nd.dentry->d_inode, nd.last);
    if (ret == 0)
    {
        inode_state_change(inode, 0, I_ORPHAN | I_LINKABLE);
        vfs_dcache_invalidate(rnew);
    }
    vfs_path_release(&nd);
    vfs_fs_op_release();
    return ret;
}

int vfs_symlink(const char *target, const char *linkpath)
{
    vfs_op_t op __free(vfs_op) = vfs_op_begin();
    char *rpath __free(kfree) = kmalloc(VFS_PATH_MAX);
    if (!rpath)
        return -ENOMEM;
    int ret;
    struct vfs_ops *ops;

    if (!target || !linkpath)
        return -EINVAL;
    ret = vfs_validate_path(linkpath);
    if (ret != 0)
        return ret;
    vfs_resolve_dirs(linkpath, rpath, VFS_PATH_MAX);
    linkpath = rpath;
    if (!ir0_current_cred())
        return -ESRCH;
    ret = may_create(linkpath);
    if (ret != 0)
        return ret;
    ops = vfs_ops_for_path(linkpath);
    if (!ops)
        return -ENOENT;
    {
        struct nameidata nd;
        int used = 0;

        ret = vfs_path_walk(linkpath, LOOKUP_PARENT, &nd);
        if (ret == 0 && nd.dentry && nd.dentry->d_inode && nd.last[0])
        {
            ret = inode_symlink(nd.dentry->d_inode, nd.last, target);
            used = ret != -ENOSYS;
        }
        vfs_path_release(&nd);
        if (used)
        {
            if (ret == 0)
            {
                vfs_dcache_invalidate(linkpath);
                fsnotify_create(linkpath);
            }
            return ret;
        }
    }
    /* Linux vfs_symlink(): a filesystem without symlinks is EPERM. */
    if (!ops->symlink)
        return -EPERM;
    return vfs_ops_symlink(ops, target, linkpath);
}

int vfs_mknod(const char *path, mode_t mode, dev_t rdev)
{
    vfs_op_t op __free(vfs_op) = vfs_op_begin();
    char *rpath __free(kfree) = kmalloc(VFS_PATH_MAX);
    if (!rpath)
        return -ENOMEM;
    struct vfs_ops *ops;
    stat_t st;
    int ret;

    ret = vfs_validate_path(path);
    if (ret != 0)
        return ret;
    vfs_resolve_dirs(path, rpath, VFS_PATH_MAX);
    path = rpath;
    if (!ir0_current_cred())
        return -ESRCH;
    if (vfs_stat(path, &st) == 0)
        return -EEXIST;
    ret = may_create(path);
    if (ret != 0)
        return ret;
    if (vfs_mount_is_readonly(path))
        return -EROFS;
    ops = vfs_ops_for_path(path);
    if (!ops)
        return -ENOENT;
    {
        struct nameidata nd;
        int used = 0;

        ret = vfs_path_walk(path, LOOKUP_PARENT, &nd);
        if (ret == 0 && nd.dentry && nd.dentry->d_inode && nd.last[0])
        {
            ret = inode_mknod(nd.dentry->d_inode, nd.last, mode, rdev);
            used = ret != -ENOSYS;
        }
        vfs_path_release(&nd);
        if (used)
        {
            if (ret != 0)
                return ret;
            vfs_dcache_invalidate(path);
            fsnotify_create(path);
            return vfs_init_owner(ops, path);
        }
    }
    /* Linux vfs_mknod(): a filesystem without mknod is EPERM. */
    if (!ops->mknod)
        return -EPERM;
    ret = vfs_ops_mknod(ops, path, mode, rdev);
    if (ret != 0)
        return ret;
    return vfs_init_owner(ops, path);
}

int vfs_kern_mknod(const char *path, mode_t mode, dev_t rdev, uid_t uid,
                   gid_t gid)
{
    struct vfs_ops *ops;
    stat_t st;
    int ret;

    ret = vfs_validate_path(path);
    if (ret != 0)
        return ret;
    vfs_fs_op_acquire();
    ops = vfs_ops_for_path(path);
    if (!ops || !ops->stat)
        ret = -ENOENT;
    else if (vfs_ops_stat(ops, path, &st) == 0)
        ret = ((st.st_mode & S_IFMT) == (mode & S_IFMT) &&
               (S_ISDIR(mode) || st.st_rdev == rdev)) ? 0 : -EEXIST;
    else if (S_ISDIR(mode))
        ret = ops->mkdir ? vfs_ops_mkdir(ops, path, mode & 07777) : -EPERM;
    else
        ret = ops->mknod ? vfs_ops_mknod(ops, path, mode, rdev) : -EPERM;
    if (ret == 0 && ops->chmod)
        ret = vfs_ops_chmod(ops, path, mode & 07777);
    if (ret == 0 && ops->chown)
        ret = vfs_ops_chown(ops, path, uid, gid);
    vfs_fs_op_release();
    return ret;
}

int vfs_kern_symlink(const char *target, const char *path)
{
    struct vfs_ops *ops;
    stat_t st;
    int ret;

    ret = vfs_validate_path(path);
    if (ret != 0)
        return ret;
    vfs_fs_op_acquire();
    ops = vfs_ops_for_path(path);
    if (!ops || !ops->stat)
        ret = -ENOENT;
    else if (vfs_ops_stat(ops, path, &st) == 0)
        ret = -EEXIST;
    else
        ret = ops->symlink ? vfs_ops_symlink(ops, target, path) : -EPERM;
    vfs_fs_op_release();
    return ret;
}

int vfs_kern_unlink(const char *path)
{
    struct vfs_ops *ops;
    int ret;

    ret = vfs_validate_path(path);
    if (ret != 0)
        return ret;
    vfs_fs_op_acquire();
    ops = vfs_ops_for_path(path);
    ret = ops && ops->unlink ? vfs_ops_unlink(ops, path) : -ENOENT;
    vfs_fs_op_release();
    return ret;
}

int vfs_readlink(const char *path, char *buf, size_t buflen)
{
    vfs_op_t op __free(vfs_op) = vfs_op_begin();
    char *rpath __free(kfree) = kmalloc(VFS_PATH_MAX);
    if (!rpath)
        return -ENOMEM;
    int ret;
    struct vfs_ops *ops;

    if (!path || !buf || buflen == 0)
        return -EINVAL;
    ret = vfs_validate_path(path);
    if (ret != 0)
        return ret;
    /* "link/" resolves through the link to a directory: not a symlink. */
    if (path[1] != '\0' && path[strlen(path) - 1] == '/')
    {
        struct nameidata nd;

        ret = vfs_path_walk(path, LOOKUP_FOLLOW, &nd);
        vfs_path_release(&nd);
        return ret ? ret : -EINVAL;
    }
    /* The walk to the link's directory reports ELOOP, ENOENT, ENOTDIR. */
    {
        struct nameidata nd;

        ret = vfs_path_walk(path, LOOKUP_PARENT, &nd);
        if (ret == 0)
            ret = vfs_path_join_last(&nd, rpath, VFS_PATH_MAX);
        vfs_path_release(&nd);
        if (ret != 0)
            return ret;
    }
    path = rpath;
    {
        struct nameidata nd;
        int got;

        ret = vfs_path_walk(path, 0, &nd);
        if (ret == 0 && nd.dentry && nd.dentry->d_inode)
        {
            got = inode_readlink(nd.dentry->d_inode, buf, buflen);
            vfs_path_release(&nd);
            if (got != -ENOSYS)
                return got;
        }
        else
            vfs_path_release(&nd);
    }
    ops = vfs_ops_for_path(path);
    if (!ops || !ops->readlink)
        return -ENOSYS;
    return vfs_ops_readlink(ops, path, buf, buflen);
}

/*
 * Nonzero when the directory @path lists any entry besides "." and "..".
 * It asks the backend directly: replacing a directory needs no read
 * permission on it.
 */
static int vfs_dir_has_entries(const char *path)
{
    struct vfs_ops *ops = vfs_ops_for_path(path);
    struct vfs_dirent *ents;
    struct nameidata nd;
    int n;
    int i;
    int found = 0;

    ents = kmalloc(3 * sizeof(*ents));
    if (!ents)
        return -ENOMEM;
    n = -ENOSYS;
    if (vfs_path_walk(path, LOOKUP_FOLLOW, &nd) == 0 && nd.dentry &&
        nd.dentry->d_inode)
        n = inode_readdir(nd.dentry->d_inode, ents, 3);
    vfs_path_release(&nd);
    if (n == -ENOSYS)
    {
        if (!ops || !ops->readdir)
        {
            kfree(ents);
            return -ENOSYS;
        }
        n = vfs_ops_readdir(ops, path, ents, 3);
    }
    for (i = 0; i < n && !found; i++)
        found = strcmp(ents[i].name, ".") != 0 && strcmp(ents[i].name, "..") != 0;
    kfree(ents);
    return n < 0 ? n : found;
}

/*
 * vfs_rename - Linux rename(2) within one mount. An existing target is
 * replaced only by an object of the same kind: a non-directory over a
 * directory is EISDIR, a directory over a non-directory ENOTDIR, and a
 * directory over a non-empty directory ENOTEMPTY. Two names for the same
 * file leave both in place.
 *
 * Permissions follow vfs_rename() in fs/namei.c: the old name is deleted
 * and the new one created, or deleted first when it exists, each with the
 * check of its own directory (may_delete(), may_create()); the file itself
 * needs nothing. A directory that moves to another parent also needs
 * write on itself, for its ".." entry.
 */
int vfs_rename(const char *oldpath, const char *newpath)
{
    vfs_op_t op __free(vfs_op) = vfs_op_begin();
    char *rold __free(kfree) = kmalloc(VFS_PATH_MAX);
    if (!rold)
        return -ENOMEM;
    char *rnew __free(kfree) = kmalloc(VFS_PATH_MAX);
    if (!rnew)
        return -ENOMEM;
    int ret = vfs_validate_path(oldpath);
    if (ret != 0) return ret;
    ret = vfs_validate_path(newpath);
    if (ret != 0) return ret;
    vfs_resolve_dirs(oldpath, rold, VFS_PATH_MAX);
    vfs_resolve_dirs(newpath, rnew, VFS_PATH_MAX);
    oldpath = rold;
    newpath = rnew;
    if (!ir0_current_cred())
        return -ESRCH;

    stat_t st_old;
    stat_t st_new;
    int have_new;
    bool isdir;
    char *old_parent __free(kfree) = kmalloc(VFS_PATH_MAX);
    if (!old_parent)
        return -ENOMEM;
    char *new_parent __free(kfree) = kmalloc(VFS_PATH_MAX);
    if (!new_parent)
        return -ENOMEM;
    struct vfs_ops *ops;

    /* ENOTDIR for a file on the way, ENOENT for a missing name. */
    int stat_err = vfs_stat(oldpath, &st_old);
    if (stat_err != 0)
        return stat_err;

    struct vfs_mount *m_old = vfs_find_mount(oldpath);
    struct vfs_mount *m_new = vfs_find_mount(newpath);
    if (m_old != m_new)
        return -EXDEV;

    have_new = vfs_stat(newpath, &st_new) == 0;
    if (have_new &&
        (strcmp(oldpath, newpath) == 0 ||
         (st_old.st_ino != 0 && st_old.st_ino == st_new.st_ino &&
          st_old.st_dev == st_new.st_dev)))
        return 0;

    isdir = S_ISDIR(st_old.st_mode);
    /* A directory cannot become its own descendant. */
    if (isdir && strncmp(newpath, oldpath, strlen(oldpath)) == 0 &&
        newpath[strlen(oldpath)] == '/')
        return -EINVAL;
    ret = may_delete(oldpath, &st_old, isdir);
    if (ret != 0)
        return ret;
    ret = have_new ? may_delete(newpath, &st_new, isdir) : may_create(newpath);
    if (ret != 0)
        return ret;
    if (isdir)
    {
        ret = vfs_parent_dir(oldpath, old_parent, VFS_PATH_MAX);
        if (ret == 0)
            ret = vfs_parent_dir(newpath, new_parent, VFS_PATH_MAX);
        if (ret != 0)
            return ret;
        if (strcmp(old_parent, new_parent) != 0 &&
            generic_permission(ir0_current_cred(), &st_old,
                               ACCESS_WRITE) != 0)
            return -EACCES;
    }

    if (have_new && S_ISDIR(st_new.st_mode))
    {
        ret = vfs_dir_has_entries(newpath);
        if (ret != 0)
            return ret < 0 ? ret : -ENOTEMPTY;
    }

    ops = vfs_ops_for_path(oldpath);
    if (!ops)
        return -ENOSYS;
    /* link + unlink cannot move a directory; only a backend rename can. */
    if (S_ISDIR(st_old.st_mode) && !ops->rename &&
        !(ops->iops && ops->iops->rename))
        return -EISDIR;

    if (have_new)
    {
        ret = S_ISDIR(st_new.st_mode) ? vfs_rmdir(newpath) : vfs_unlink(newpath);
        if (ret != 0)
            return ret;
    }

    {
        struct nameidata old_nd;
        struct nameidata new_nd;
        int used = 0;

        ret = vfs_path_walk(oldpath, LOOKUP_PARENT, &old_nd);
        if (ret == 0)
            ret = vfs_path_walk(newpath, LOOKUP_PARENT, &new_nd);
        else
            memset(&new_nd, 0, sizeof(new_nd));
        if (ret == 0 && old_nd.dentry && old_nd.dentry->d_inode &&
            new_nd.dentry && new_nd.dentry->d_inode &&
            old_nd.last[0] && new_nd.last[0])
        {
            struct fsnotify_obj obj;
            struct fsnotify_obj old;

            fsnotify_prepare(oldpath, &obj);
            fsnotify_prepare(newpath, &old);
            ret = inode_rename(old_nd.dentry->d_inode, old_nd.last,
                               new_nd.dentry->d_inode, new_nd.last);
            used = ret != -ENOSYS;
            if (used && ret == 0)
            {
                vfs_dcache_invalidate(oldpath);
                vfs_dcache_invalidate(newpath);
                fsnotify_move(oldpath, newpath, &obj, &old);
            }
        }
        vfs_path_release(&old_nd);
        if (new_nd.w || new_nd.dentry)
            vfs_path_release(&new_nd);
        if (used)
            return ret;
        if (ret != 0 && ret != -ENOSYS)
            return ret;
    }

    if (ops->rename)
        return vfs_ops_rename(ops, oldpath, newpath);
    if (!ops->link)
        return -ENOSYS;
    ret = vfs_ops_link(ops, oldpath, newpath);
    if (ret != 0)
        return ret;
    return vfs_unlink(oldpath);
}

int vfs_rmdir(const char *path)
{
    vfs_op_t op __free(vfs_op) = vfs_op_begin();
    char *rpath __free(kfree) = kmalloc(VFS_PATH_MAX);
    if (!rpath)
        return -ENOMEM;
    int ret = vfs_validate_path(path);
    if (ret != 0) return ret;
    vfs_resolve_dirs(path, rpath, VFS_PATH_MAX);
    path = rpath;
    if (!ir0_current_cred())
        return -ESRCH;

    char *norm __free(kfree) = kmalloc(VFS_PATH_MAX);
    if (!norm)
        return -ENOMEM;
    if (normalize_path(path, norm, VFS_PATH_MAX) != 0)
        return -ENAMETOOLONG;
    if (strcmp(norm, "/") == 0)
        return -EPERM;

    stat_t st;
    /* ENOTDIR for a file on the way, ENOENT for a missing name. */
    int stat_err = vfs_stat(norm, &st);
    if (stat_err != 0)
        return stat_err;

    ret = may_delete(norm, &st, true);
    if (ret != 0)
        return ret;

    struct vfs_ops *ops = vfs_ops_for_path(norm);
    if (!ops)
        return -ENOSYS;
    {
        struct nameidata nd;
        struct fsnotify_obj obj;
        int used = 0;

        fsnotify_prepare(norm, &obj);
        ret = vfs_path_walk(norm, LOOKUP_PARENT, &nd);
        if (ret == 0 && nd.dentry && nd.dentry->d_inode && nd.last[0])
        {
            ret = inode_rmdir(nd.dentry->d_inode, nd.last);
            used = ret != -ENOSYS;
        }
        vfs_path_release(&nd);
        if (used)
        {
            if (ret == 0)
            {
                vfs_dcache_invalidate(norm);
                fsnotify_remove(norm, &obj);
            }
            return ret;
        }
    }
    if (!ops->rmdir)
        return -ENOSYS;
    return vfs_ops_rmdir(ops, norm);
}

int vfs_readdir(const char *path, struct vfs_dirent *entries, int max)
{
    vfs_op_t op __free(vfs_op) = vfs_op_begin();
    char *rpath __free(kfree) = kmalloc(VFS_PATH_MAX);
    if (!rpath)
        return -ENOMEM;

    if (!path || !entries || max <= 0)
        return -EINVAL;
    int ret = vfs_validate_path(path);
    if (ret != 0) return ret;
    vfs_resolve_dirs(path, rpath, VFS_PATH_MAX);
    path = rpath;
    if (!ir0_current_cred())
        return -ESRCH;

    stat_t st;
    if (vfs_stat(path, &st) != 0)
        return -EACCES;
    if ((st.st_mode & S_IFMT) != 0 && !S_ISDIR(st.st_mode))
        return -ENOTDIR;
    /* Listing a directory reads it; search only lets a path go through. */
    if (generic_permission(ir0_current_cred(), &st, ACCESS_READ) != 0)
        return -EACCES;

    {
        struct nameidata nd;
        int listed;

        ret = vfs_path_walk(path, LOOKUP_FOLLOW, &nd);
        if (ret == 0 && nd.dentry && nd.dentry->d_inode)
        {
            listed = inode_readdir(nd.dentry->d_inode, entries, max);
            vfs_path_release(&nd);
            if (listed != -ENOSYS)
                return listed;
        }
        else
            vfs_path_release(&nd);
    }

    struct vfs_ops *ops = vfs_ops_for_path(path);
    if (!ops || !ops->readdir)
        return -ENOSYS;
    return vfs_ops_readdir(ops, path, entries, max);
}

/*
 * Linux chown_common(): the mode a non-directory keeps after a chown. It
 * loses S_ISUID, and S_ISGID when group-executable or, without CAP_FSETID,
 * outside its group.
 */
static mode_t chown_kept_mode(const struct ir0_task_cred *cred, const stat_t *st)
{
    mode_t mode = st->st_mode & 07777;
    mode_t kept = mode & ~(mode_t)S_ISUID;

    if ((mode & S_ISGID) &&
        ((mode & S_IXGRP) || !in_group_or_capable(cred, st->st_gid)))
        kept &= ~(mode_t)S_ISGID;
    return kept;
}

/*
 * Linux setattr_prepare() for chown_ok()/chgrp_ok(): without CAP_CHOWN only
 * the owner may act, keeping the owner and choosing a group it belongs to.
 * Dropping the set-id bits is a chmod: the owner or CAP_FOWNER.
 */
static int chown_permitted(const struct ir0_task_cred *cred, const stat_t *st,
                           uid_t owner, gid_t group)
{
    bool is_owner = cred->euid == st->st_uid;

    if (owner != (uid_t)-1 && !(is_owner && owner == st->st_uid) &&
        !capable(CAP_CHOWN))
        return -EPERM;
    if (group != (gid_t)-1 &&
        !(is_owner && (group == st->st_gid || cred_in_group(cred, group))) &&
        !capable(CAP_CHOWN))
        return -EPERM;
    if (!S_ISDIR(st->st_mode) &&
        chown_kept_mode(cred, st) != (st->st_mode & 07777) &&
        !inode_owner_or_capable(cred, st->st_uid))
        return -EPERM;
    return 0;
}

/*
 * Linux setattr_prepare() for a chmod: the owner or CAP_FOWNER, and S_ISGID
 * goes away from *@mode outside the file's group without CAP_FSETID.
 */
static int chmod_prepare(const struct ir0_task_cred *cred, const stat_t *st,
                         mode_t *mode)
{
    if (!inode_owner_or_capable(cred, st->st_uid))
        return -EPERM;
    if (!in_group_or_capable(cred, st->st_gid))
        *mode &= ~(mode_t)S_ISGID;
    return 0;
}

int vfs_chown(const char *path, uid_t owner, gid_t group)
{
    vfs_op_t op __free(vfs_op) = vfs_op_begin();
    char *rpath __free(kfree) = kmalloc(VFS_PATH_MAX);
    if (!rpath)
        return -ENOMEM;

    if (!path) return -EINVAL;
    int ret = vfs_validate_path(path);
    if (ret != 0) return ret;
    vfs_resolve_dirs(path, rpath, VFS_PATH_MAX);
    path = rpath;
    const struct ir0_task_cred *cred = ir0_current_cred();
    if (!cred)
        return -ESRCH;

    stat_t st;
    ret = vfs_stat(path, &st);
    if (ret != 0)
        return ret;
    ret = chown_permitted(cred, &st, owner, group);
    if (ret != 0)
        return ret;

    struct vfs_ops *ops = vfs_ops_for_path(path);
    if (!ops || !ops->chown)
        return -ENOSYS;
    ret = vfs_ops_chown(ops, path, owner, group);
    if (ret != 0 || S_ISDIR(st.st_mode) || !ops->chmod)
        return ret;

    mode_t kept = chown_kept_mode(cred, &st);
    if (kept != (st.st_mode & 07777))
        ret = vfs_ops_chmod(ops, path, kept);
    return ret;
}

int vfs_chmod(const char *path, mode_t mode)
{
    vfs_op_t op __free(vfs_op) = vfs_op_begin();
    char *rpath __free(kfree) = kmalloc(VFS_PATH_MAX);
    if (!rpath)
        return -ENOMEM;

    if (!path)
        return -EINVAL;
    int ret = vfs_validate_path(path);
    if (ret != 0)
        return ret;
    vfs_resolve_dirs(path, rpath, VFS_PATH_MAX);
    path = rpath;
    if (!ir0_current_cred())
        return -ESRCH;

    stat_t st;
    ret = vfs_stat(path, &st);
    if (ret != 0)
        return ret;
    ret = chmod_prepare(ir0_current_cred(), &st, &mode);
    if (ret != 0)
        return ret;

    struct vfs_ops *ops = vfs_ops_for_path(path);
    if (!ops || !ops->chmod)
        return -ENOSYS;
    return vfs_ops_chmod(ops, path, mode);
}

/* Whether @f changes its attributes through its inode. */
static bool file_setattr_by_inode(const struct vfs_file *f)
{
    return f->inode && f->inode->i_sb->s_op->iops->setattr;
}

int vfs_fchown(struct vfs_file *f, uid_t owner, gid_t group)
{
    vfs_op_t op __free(vfs_op) = vfs_op_begin();
    const struct ir0_task_cred *cred = ir0_current_cred();
    struct iattr ia = { 0 };
    stat_t st;
    int ret;

    if (!f)
        return -EBADF;
    if (!file_setattr_by_inode(f))
        return vfs_chown(f->path, owner, group);
    if (!cred)
        return -ESRCH;
    ret = inode_stat(f->inode, &st);
    if (ret == 0)
        ret = chown_permitted(cred, &st, owner, group);
    if (ret != 0)
        return ret;
    if (owner != (uid_t)-1)
    {
        ia.ia_valid |= ATTR_UID;
        ia.ia_uid = owner;
    }
    if (group != (gid_t)-1)
    {
        ia.ia_valid |= ATTR_GID;
        ia.ia_gid = group;
    }
    if (!S_ISDIR(st.st_mode))
    {
        ia.ia_mode = chown_kept_mode(cred, &st);
        if (ia.ia_mode != (st.st_mode & 07777))
            ia.ia_valid |= ATTR_MODE;
    }
    return inode_setattr(f->inode, &ia);
}

int vfs_fchmod(struct vfs_file *f, mode_t mode)
{
    vfs_op_t op __free(vfs_op) = vfs_op_begin();
    struct iattr ia = { .ia_valid = ATTR_MODE };
    stat_t st;
    int ret;

    if (!f)
        return -EBADF;
    if (!file_setattr_by_inode(f))
        return vfs_chmod(f->path, mode);
    if (!ir0_current_cred())
        return -ESRCH;
    ret = inode_stat(f->inode, &st);
    if (ret == 0)
        ret = chmod_prepare(ir0_current_cred(), &st, &mode);
    if (ret != 0)
        return ret;
    ia.ia_mode = mode & 07777;
    return inode_setattr(f->inode, &ia);
}

int vfs_truncate_file(const char *path, size_t length, struct inode **cached)
{
    vfs_op_t op __free(vfs_op) = vfs_op_begin();
    char *rpath __free(kfree) = kmalloc(VFS_PATH_MAX);
    if (!rpath)
        return -ENOMEM;

    if (!path)
        return -EINVAL;
    if (!ir0_current_cred())
        return -ESRCH;
    int ret = vfs_validate_path(path);
    if (ret != 0)
        return ret;
    vfs_resolve_dirs(path, rpath, VFS_PATH_MAX);
    /* truncate(2) follows symlinks: a loop is ELOOP, not the link itself. */
    ret = vfs_follow_symlinks(rpath, VFS_PATH_MAX);
    if (ret != 0)
        return ret;
    path = rpath;
    stat_t st;
    if (vfs_stat(path, &st) != 0 ||
        generic_permission(ir0_current_cred(), &st, ACCESS_WRITE) != 0)
        return -EACCES;

    /* Linux inode_newsize_ok(): growing past RLIMIT_FSIZE is SIGXFSZ, EFBIG. */
    if (process_get_current() &&
        length > process_get_current()->rlimits[IR0_RLIMIT_FSIZE].rlim_cur)
    {
        (void)send_signal(process_get_current()->task.pid, SIGXFSZ);
        return -EFBIG;
    }

    struct vfs_ops *ops = vfs_ops_for_path(path);
    if (!ops || !ops->truncate)
        return -ENOSYS;
    return vfs_ops_truncate(ops, path, length, cached);
}

int vfs_truncate(const char *path, size_t length)
{
    struct inode *inode = NULL;
    int ret = vfs_truncate_file(path, length, &inode);

    if (ret == 0)
        filemap_unmap_truncated(inode, length);
    iput(inode);
    return ret;
}

/*
 * Who may set the times (Linux may_setattr(), setattr_prepare()): the owner
 * or CAP_FOWNER any, and whoever may write the file both to now (@now).
 */
static int utimens_permitted(const struct ir0_task_cred *cred,
                             const stat_t *st, bool now)
{
    if (inode_owner_or_capable(cred, st->st_uid))
        return 0;
    if (!now)
        return -EPERM;
    return generic_permission(cred, st, ACCESS_WRITE);
}

int vfs_utimens(const char *path, const struct timespec times[2])
{
    vfs_op_t op __free(vfs_op) = vfs_op_begin();
    char *rpath __free(kfree) = kmalloc(VFS_PATH_MAX);
    if (!rpath)
        return -ENOMEM;
    struct vfs_ops *ops;
    struct timespec set[2];
    stat_t st;

    if (!path)
        return -EINVAL;
    if (!ir0_current_cred())
        return -ESRCH;
    if (vfs_validate_path(path) != 0)
        return -EINVAL;
    vfs_resolve_dirs(path, rpath, VFS_PATH_MAX);
    path = rpath;
    /* ENOTDIR for a file on the way, ENOENT for a missing name. */
    int ret = vfs_stat(path, &st);
    if (ret != 0)
        return ret;

    ops = vfs_ops_for_path(path);
    if (!ops || !ops->utimens)
        return -ENOSYS;
    if (times)
    {
        const time_t old[2] = { st.st_atime, st.st_mtime };
        int i;

        /* Linux vfs_utimes(): both now is a NULL @times, both kept is a no-op. */
        if (times[0].tv_nsec == IR0_UTIME_OMIT &&
            times[1].tv_nsec == IR0_UTIME_OMIT)
            return 0;
        for (i = 0; i < 2; i++)
        {
            set[i] = times[i];
            if (times[i].tv_nsec == IR0_UTIME_NOW)
                set[i].tv_sec = clock_get_current_time();
            else if (times[i].tv_nsec == IR0_UTIME_OMIT)
                set[i].tv_sec = old[i];
            else if (times[i].tv_nsec < 0 || times[i].tv_nsec >= 1000000000L)
                return -EINVAL;
            else
                continue;
            set[i].tv_nsec = 0;
        }
        if (times[0].tv_nsec != IR0_UTIME_NOW ||
            times[1].tv_nsec != IR0_UTIME_NOW)
        {
            ret = utimens_permitted(ir0_current_cred(), &st, false);
            return ret != 0 ? ret : vfs_ops_utimens(ops, path, set);
        }
    }
    ret = utimens_permitted(ir0_current_cred(), &st, true);
    if (ret != 0)
        return ret;
    return vfs_ops_utimens(ops, path, NULL);
}
