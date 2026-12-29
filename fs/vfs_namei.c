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
#include <ir0/atomic.h>
#include <ir0/cpu.h>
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
#include <ir0/path_user.h>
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
    /* The mount entered at that directory, held; NULL: that of the one above. */
    struct vfs_mount *mnt[NAMEI_DEPTH];
};

/*
 * One idle set of buffers per CPU (Linux names_cachep): a walk is short and
 * they are large. Not zeroed when taken again.
 */
static atomic64_t walk_cache[NR_CPUS];

static struct nd_walk *nd_walk_get(void)
{
    atomic64_t *slot = &walk_cache[cpu_id()];
    int64_t w = atomic64_read(slot);

    if (w && atomic64_cmpxchg(slot, w, 0) == w)
        return (struct nd_walk *)(uintptr_t)w;
    return kmalloc(sizeof(struct nd_walk));
}

static void nd_walk_put(struct nd_walk *w)
{
    if (w && atomic64_cmpxchg(&walk_cache[cpu_id()], 0, (int64_t)(uintptr_t)w) != 0)
        kfree(w);
}

/* The current directory of the walk. */
static struct dentry *nd_top(const struct nameidata *nd)
{
    return nd->w->stack[nd->depth - 1];
}

/* The mount of the current directory. */
static struct vfs_mount *nd_mnt(const struct nameidata *nd)
{
    int i = nd->depth - 1;

    while (!nd->w->mnt[i])
        i--;
    return nd->w->mnt[i];
}

/* Did a name or a mount change since the walk without references began? */
static int nd_stale(const struct nameidata *nd)
{
    return d_seq_retry(nd->d_seq) || mount_seq_retry(nd->m_seq);
}

/*
 * The walk goes on with references, to all it stands in: for what sleeps.
 * -ECHILD: from the beginning (Linux try_to_unlazy()).
 */
static int nd_unlazy(struct nameidata *nd)
{
    int stale;
    int n;

    for (n = 0; n < nd->depth && dget_rcu(nd->w->stack[n]); n++)
        (void)mntget(nd->w->mnt[n]);
    smp_mb(); /* mount_write_lock() */
    stale = n < nd->depth || nd_stale(nd);
    nd->rcu = 0;
    rcu_read_unlock();
    nd->depth = n;
    return stale ? -ECHILD : 0;
}

/* The walk ends at @d of @m, which the caller only looks at. */
static int nd_end(struct nameidata *nd, struct dentry *d, struct vfs_mount *m)
{
    int stale;

    if (!nd->rcu)
    {
        nd->mnt = mntget(m);
        nd->dentry = dget(d);
        return 0;
    }
    if (dget_rcu(d))
    {
        nd->mnt = mntget(m);
        nd->dentry = d;
    }
    smp_mb(); /* mount_write_lock() */
    stale = !nd->dentry || nd_stale(nd);
    nd->rcu = 0;
    rcu_read_unlock();
    nd->depth = 0;
    return stale ? -ECHILD : 0;
}

/* Let go of what a walk met and does not go into. */
static void nd_put(const struct nameidata *nd, struct dentry *d,
                   struct vfs_mount *m)
{
    if (nd->rcu)
        return;
    dput(d);
    mntput(m);
}

/*
 * Enter @d as the new current directory, the root of the mount @m unless
 * that is NULL. Both references are taken over.
 */
static int nd_push(struct nameidata *nd, struct dentry *d, struct vfs_mount *m)
{
    if (nd->depth >= NAMEI_DEPTH)
    {
        nd_put(nd, d, m);
        return -ENAMETOOLONG;
    }
    nd->w->plen[nd->depth] = (unsigned short)strlen(nd->path);
    nd->w->mnt[nd->depth] = m;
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
    nd->depth--;
    nd_put(nd, nd->w->stack[nd->depth], nd->w->mnt[nd->depth]);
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
    int ret;

    if (!(nd->flags & LOOKUP_PERM) || !cred || inode_search_all(dir) ||
        capable(CAP_DAC_READ_SEARCH))
        return 0;
    if (nd->rcu)
    {
        ret = nd_unlazy(nd);
        if (ret != 0)
            return ret;
    }
    return inode_may_search(dir, cred);
}

/* The names of the directory @dir do not change until dir_unlock_shared(). */
static void dir_lock_shared(struct inode *dir)
{
    sb_ops_begin(dir->i_sb);
    down_read(&dir->i_data_sem);
}

static void dir_unlock_shared(struct inode *dir)
{
    up_read(&dir->i_data_sem);
    sb_ops_end(dir->i_sb);
}

/* Nobody else looks up or changes the names of @dir until dir_unlock(). */
static void dir_lock(struct inode *dir)
{
    sb_ops_begin(dir->i_sb);
    down_write(&dir->i_data_sem);
}

static void dir_unlock(struct inode *dir)
{
    up_write(&dir->i_data_sem);
    sb_ops_end(dir->i_sb);
}

/*
 * The child @name of the directory @dir, whose names are locked: from the
 * dentry cache, else from the filesystem's lookup, then cached.
 */
static int lookup_locked(struct dentry *dir, const char *name, size_t len,
                         struct dentry **out)
{
    struct super_block *sb = dir->d_sb;
    char cname[VFS_NAME_MAX + 1];
    struct inode *inode = NULL;
    stat_t st;
    int ret;

    if (d_is_dead(dir))
        return -ENOENT;
    *out = d_lookup(dir, name, len);
    if (*out)
        return 0;
    if (len > VFS_NAME_MAX)
        return -ENAMETOOLONG;
    memcpy(cname, name, len);
    cname[len] = '\0';
    memset(&st, 0, sizeof(st));
    ret = sb->i_op->lookup(dir->d_inode, cname, &st);
    if (ret == 0)
    {
        inode = iget(sb, dir->d_inode, cname, &st);
        if (!inode)
            return -ENOMEM;
    }
    else if (ret != -ENOENT)
    {
        return ret;
    }
    *out = d_add(dir, name, len, inode);
    return *out ? 0 : -ENOMEM;
}

/* The same when nobody locked @dir. LOOKUP_CACHED: only from the cache. */
static int lookup_child(struct dentry *dir, const char *name, size_t len,
                        unsigned int flags, struct dentry **out)
{
    int ret;

    *out = d_lookup(dir, name, len);
    if (*out)
        return 0;
    if (flags & LOOKUP_CACHED)
        return -EAGAIN;
    dir_lock_shared(dir->d_inode);
    ret = lookup_locked(dir, name, len, out);
    dir_unlock_shared(dir->d_inode);
    d_trim();
    return ret;
}

bool vfs_dir_is_empty(struct dentry *dir)
{
    /* With "." and "..", when the filesystem lists them. */
    const int max = 3;
    struct vfs_dirent *entries __free(kfree) = kcalloc(max, sizeof(*entries));
    bool empty;
    int ret;
    int i;

    if (!entries || !S_ISDIR(dir->d_inode->i_mode))
        return false;
    dir_lock_shared(dir->d_inode);
    ret = dir->d_sb->i_op->readdir(dir->d_inode, entries, max);
    dir_unlock_shared(dir->d_inode);
    empty = ret >= 0;
    for (i = 0; i < ret; i++)
        if (strcmp(entries[i].name, ".") && strcmp(entries[i].name, ".."))
            empty = false;
    return empty;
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

/* The mount on @d, which the walk met in its directory, or NULL. */
static struct vfs_mount *nd_mounted(const struct nameidata *nd,
                                    const struct dentry *d)
{
    struct vfs_mount *m;

    if (!d_mountpoint(d))
        return NULL;
    m = nd->rcu ? lookup_mnt_rcu(nd_mnt(nd), d) : lookup_mnt(nd_mnt(nd), d);
    if (m && m->mnt_expiry_mark && !(nd->flags & LOOKUP_NO_EXPIRE))
        m->mnt_expiry_mark = 0;
    return m;
}

/*
 * What the walk meets as @name, @len bytes: what the directory has, or the
 * root of what is mounted on that, in @mnt. With references, but in an RCU
 * walk, which this may end.
 */
static int nd_step(struct nameidata *nd, const char *name, size_t len,
                   struct vfs_mount **mnt, struct dentry **child)
{
    struct dentry *d;
    int ret;

    *mnt = NULL;
    if (nd->rcu)
    {
        *child = d_lookup_rcu(nd_top(nd), name, len, nd->d_seq);
        if (*child)
        {
            *mnt = nd_mounted(nd, *child);
            if (*mnt)
                *child = (*mnt)->mnt_root;
            return 0;
        }
        ret = nd_unlazy(nd);
        if (ret != 0)
            return ret;
    }
    ret = lookup_child(nd_top(nd), name, len, nd->flags, &d);
    if (ret != 0)
        return ret;
    *mnt = nd_mounted(nd, d);
    *child = *mnt ? dget((*mnt)->mnt_root) : d;
    if (*mnt)
        dput(d);
    return 0;
}

static int path_walk(const char *path, unsigned int flags, struct nameidata *nd)
{
    char *todo;
    char *target;
    struct vfs_mount *m;
    struct dentry *child;
    const char *p;
    int ret = 0;

    nd->path = NULL;
    nd->last[0] = '\0';
    nd->last_type = LAST_ROOT;
    nd->dentry = NULL;
    nd->mnt = NULL;
    nd->flags = flags;
    nd->links = 0;
    nd->depth = 0;
    nd->rcu = 0;
    nd->w = NULL;
    /* Like the mount table: a relative name is on no filesystem. */
    if (!path || path[0] != '/')
        return -ENODEV;
    if (strlen(path) >= VFS_PATH_MAX)
        return -ENAMETOOLONG;
    nd->w = nd_walk_get();
    if (!nd->w)
        return -ENOMEM;
    nd->path = nd->w->path;
    nd->path[0] = '\0';
    todo = nd->w->todo;
    target = nd->w->target;
    memcpy(todo, path, strlen(path) + 1);
    if (fs_root_name(nd->w->root, VFS_PATH_MAX) <= 1)
        nd->w->root[0] = '\0';

    if (flags & LOOKUP_RCU)
    {
        rcu_read_lock();
        nd->rcu = 1;
        nd->m_seq = mount_seq_begin();
        nd->d_seq = d_seq_begin();
        m = root_mnt_rcu();
        child = m ? m->mnt_root : NULL;
    }
    else
    {
        m = root_mnt();
        child = m ? dget(m->mnt_root) : NULL;
    }
    if (!child)
    {
        nd_put(nd, NULL, m);
        ret = -ENODEV;
        goto out;
    }
    ret = nd_push(nd, child, m);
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
        int follow;
        struct inode *inode;

        while (*p == '/')
            p++;
        if (*p == '\0')
        {
            /* The walk ended on a directory ("/" or a trailing ".."). */
            if (!(flags & LOOKUP_PARENT))
                ret = nd_end(nd, nd_top(nd), nd_mnt(nd));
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
        {
            nd->last_type = LAST_DOT;
            continue;
        }
        if (len == 2 && name[0] == '.' && name[1] == '.')
        {
            nd->last_type = LAST_DOTDOT;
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
            nd->last_type = LAST_NORM;
            break;
        }

        ret = nd_append(nd, name, len);
        if (ret != 0)
            goto out;
        for (;;)
        {
            ret = nd_step(nd, name, len, &m, &child);
            if (ret != 0)
                goto out;
            inode = child->d_inode;
            follow = inode && S_ISLNK(inode->i_mode) &&
                     (!is_last || slash || (flags & LOOKUP_FOLLOW));
            if (!follow || !nd->rcu)
                break;
            /* Its target may have to come from the disk. */
            ret = nd_unlazy(nd);
            if (ret != 0)
                goto out;
        }
        if (follow)
        {
            if (++nd->links > VFS_MAXSYMLINKS)
            {
                dput(child);
                mntput(m);
                ret = -ELOOP;
                goto out;
            }
            ret = inode_readlink(inode, target, VFS_PATH_MAX);
            if (ret >= VFS_PATH_MAX)
                ret = -ENAMETOOLONG;
            else if (ret > 0)
                ret = 0;
            dput(child);
            mntput(m);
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
            int is_dir = inode && S_ISDIR(inode->i_mode);

            if (nd->rcu)
            {
                ret = nd_end(nd, child, m ? m : nd_mnt(nd));
                if (ret != 0)
                    break;
            }
            else
            {
                nd->dentry = child;
                nd->mnt = m ? m : mntget(nd_mnt(nd));
            }
            if (!inode)
                ret = -ENOENT;
            else if (slash && !is_dir)
                ret = -ENOTDIR;
            break;
        }
        if (!inode)
        {
            nd_put(nd, child, m);
            ret = -ENOENT;
            goto out;
        }
        if (!S_ISDIR(inode->i_mode))
        {
            nd_put(nd, child, m);
            ret = -ENOTDIR;
            goto out;
        }
        ret = nd_push(nd, child, m);
        if (ret != 0)
            goto out;
    }

out:
    /* LOOKUP_PARENT: the last directory is the result. */
    if ((flags & LOOKUP_PARENT) && ret == 0)
        ret = nd_end(nd, nd_top(nd), nd_mnt(nd));
    if (nd->rcu)
    {
        /* An error: is it one of names and mounts that go together? */
        if (nd_stale(nd))
            ret = -ECHILD;
        nd->rcu = 0;
        rcu_read_unlock();
        nd->depth = 0;
    }
    while (nd->depth > 0)
    {
        dput(nd->w->stack[--nd->depth]);
        mntput(nd->w->mnt[nd->depth]);
    }
    if (nd->path[0] == '\0')
        strcpy(nd->path, "/");
    return ret;
}

int vfs_path_walk(const char *path, unsigned int flags, struct nameidata *nd)
{
    int ret = path_walk(path, flags | LOOKUP_RCU, nd);

    if (ret != -ECHILD)
        return ret;
    vfs_path_release(nd);
    return path_walk(path, flags, nd);
}

void vfs_path_release(struct nameidata *nd)
{
    dput(nd->dentry);
    nd->dentry = NULL;
    mntput(nd->mnt);
    nd->mnt = NULL;
    nd_walk_put(nd->w);
    nd->w = NULL;
    nd->path = NULL;
}

int kern_path(const char *path, struct path *out)
{
    struct nameidata nd;
    int ret;

    out->mnt = NULL;
    out->dentry = NULL;
    ret = vfs_path_walk(path, LOOKUP_FOLLOW, &nd);
    if (ret == 0)
    {
        out->dentry = nd.dentry;
        out->mnt = nd.mnt;
        nd.dentry = NULL;
        nd.mnt = NULL;
    }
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

/* ------------------------------------------------------------------ */
/*  Path operations                                                    */
/* ------------------------------------------------------------------ */

int vfs_stat(const char *path, stat_t *buf)
{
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

int vfs_statx(char *name, int follow, stat_t *buf, struct stat_mount *mnt)
{
    struct nameidata nd;
    int ret = vfs_validate_path(name);

    if (ret != 0)
        return ret;
    ret = vfs_path_walk(name, LOOKUP_PERM | (follow ? LOOKUP_FOLLOW : 0), &nd);
    if (ret == 0)
        ret = inode_stat(nd.dentry->d_inode, buf);
    if (ret == 0)
    {
        memcpy(name, nd.path, strlen(nd.path) + 1);
        if (mnt)
        {
            mnt->id = nd.mnt->mnt_id;
            mnt->root = nd.dentry == nd.mnt->mnt_root;
        }
    }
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
    ret = vfs_path_walk(path, 0, &nd);
    if (ret == 0)
    {
        *out = nd.dentry->d_inode;
        ihold(*out);
    }
    vfs_path_release(&nd);
    return ret;
}

int vfs_lookup_inode_write(const char *path, struct inode **out,
                           struct vfs_mount **mnt)
{
    struct nameidata nd;
    int ret = vfs_validate_path(path);

    if (ret != 0)
        return ret;
    ret = vfs_path_walk(path, 0, &nd);
    if (ret == 0)
        ret = mnt_want_write(nd.mnt);
    if (ret == 0)
    {
        *mnt = nd.mnt;
        *out = nd.dentry->d_inode;
        ihold(*out);
    }
    vfs_path_release(&nd);
    return ret;
}

int vfs_permission(const char *path, int access,
                   const struct ir0_task_cred *cred)
{
    struct nameidata nd;
    stat_t st;
    int ret;

    if (!path || !cred)
        return -EFAULT;
    ret = vfs_validate_path(path);
    if (ret != 0)
        return ret;
    ret = vfs_path_walk(path, 0, &nd);
    if (ret == 0)
        ret = inode_stat(nd.dentry->d_inode, &st);
    if (ret == 0 && access != 0 &&
        inode_permission(nd.dentry->d_inode, cred, &st, access) != 0)
        ret = -EACCES;
    vfs_path_release(&nd);
    return ret;
}

int vfs_name_get(const char *path, unsigned int flags, struct vfs_name *n)
{
    size_t len;
    int ret;

    memset(n, 0, sizeof(*n));
    ret = vfs_validate_path(path);
    if (ret != 0)
        return ret;
    if (!ir0_current_cred())
        return -ESRCH;
    len = strlen(path);
    n->slash = len > 1 && path[len - 1] == '/';
    ret = vfs_path_walk(path, LOOKUP_PARENT | (flags & LOOKUP_PERM), &n->nd);
    if (ret != 0)
        return ret;
    n->path = n->nd.path;
    if (n->nd.last_type != LAST_NORM)
    {
        n->dentry = dget(n->nd.dentry);
        return 0;
    }
    /* The walk is over: its names are free for the whole one. */
    ret = vfs_path_join_last(&n->nd, n->nd.w->todo, VFS_PATH_MAX);
    if (ret != 0)
        return ret;
    n->path = n->nd.w->todo;
    /* What has a mount on it is cached, where anything is. */
    if ((flags & LOOKUP_LOCK) && !(n->nd.dentry->d_sb->s_flags & SB_NOCACHE))
        n->dentry = d_lookup(n->nd.dentry, n->nd.last, strlen(n->nd.last));
    else
        ret = lookup_child(n->nd.dentry, n->nd.last, strlen(n->nd.last), 0,
                           &n->dentry);
    if (ret != 0 || !n->dentry)
        return ret;
    n->mounted = lookup_mnt(n->nd.mnt, n->dentry);
    if (n->mounted)
    {
        dput(n->dentry);
        n->dentry = dget(n->mounted->mnt_root);
    }
    return 0;
}

/* The directory that holds @n. */
static struct inode *name_dir(const struct vfs_name *n)
{
    return n->nd.dentry->d_inode;
}

/* The directory of @n was locked: what was found before may have changed. */
static int name_refresh(struct vfs_name *n)
{
    if (d_is_dead(n->nd.dentry))
        return -ENOENT;
    if (n->mounted)
        return 0;
    n->stale = n->dentry;
    n->dentry = NULL;
    return lookup_locked(n->nd.dentry, n->nd.last, strlen(n->nd.last),
                         &n->dentry);
}

int vfs_name_lock(struct vfs_name *n)
{
    /* "/", "." and ".." are no name of the directory they were found in. */
    if (n->nd.last_type != LAST_NORM)
        return 0;
    dir_lock(name_dir(n));
    n->locked = true;
    return name_refresh(n);
}

/* What waits for the directories to be unlocked. */
static void name_unlocked(struct vfs_name *n)
{
    dput(n->stale);
    n->stale = NULL;
    d_trim();
    /* Other namespaces may have mounts on what is no more. */
    if (n->dentry && d_mountpoint(n->dentry) && d_is_dead(n->dentry))
        detach_mounts(n->dentry);
    if (n->made)
        fsnotify_create(n->path);
    n->made = false;
    if (n->gone.valid)
    {
        /* The file goes with its last name, before anybody hears of it. */
        dput(n->dentry);
        n->dentry = NULL;
        fsnotify_remove(n->path, &n->gone);
        n->gone.valid = 0;
    }
}

void vfs_name_unlock(struct vfs_name *n)
{
    if (!n->locked)
        return;
    n->locked = false;
    dir_unlock(name_dir(n));
    name_unlocked(n);
}

void vfs_name_put(struct vfs_name *n)
{
    vfs_name_unlock(n);
    dput(n->dentry);
    n->dentry = NULL;
    mntput(n->mounted);
    n->mounted = NULL;
    mnt_drop_write(n->writes);
    n->writes = NULL;
    vfs_path_release(&n->nd);
}

int vfs_name_want_write(struct vfs_name *n)
{
    int ret = n->writes ? 0 : mnt_want_write(n->nd.mnt);

    if (ret == 0)
        n->writes = n->nd.mnt;
    return ret;
}

/* A new name, or one less, changes the directory: write and search on it. */
static int name_dir_writable(const struct vfs_name *n, stat_t *dir)
{
    const struct ir0_task_cred *cred = ir0_current_cred();
    int ret = inode_stat(name_dir(n), dir);

    if (ret != 0)
        return ret;
    return inode_permission(name_dir(n), cred, dir, ACCESS_WRITE | ACCESS_EXEC)
           != 0 ? -EACCES : 0;
}

int vfs_name_may_make(struct vfs_name *n)
{
    stat_t dir;
    int ret;

    if (n->dentry->d_inode)
        return -EEXIST;
    ret = vfs_name_want_write(n);
    return ret != 0 ? ret : name_dir_writable(n, &dir);
}

/* The cache forgets what @n was, and @n is what the filesystem has now. */
static int name_reload(struct vfs_name *n)
{
    d_drop_tree(n->dentry);
    dput(n->dentry);
    n->dentry = NULL;
    return lookup_locked(n->nd.dentry, n->nd.last, strlen(n->nd.last),
                         &n->dentry);
}

int vfs_name_make(struct vfs_name *n, mode_t mode, dev_t rdev, const char *target)
{
    struct inode *dir = name_dir(n);
    int ret;

    if (S_ISDIR(mode))
        ret = inode_mkdir(dir, n->nd.last, mode & 07777);
    else if (S_ISLNK(mode))
        ret = inode_symlink(dir, n->nd.last, target);
    else if (S_ISREG(mode))
        ret = inode_create(dir, n->nd.last, mode & 07777);
    else
        ret = inode_mknod(dir, n->nd.last, mode, rdev);
    if (ret == 0)
        ret = name_reload(n);
    if (ret == 0 && !n->dentry->d_inode)
        ret = -ENOENT;
    n->made = ret == 0;
    return ret;
}

/*
 * In a S_ISGID directory a new file takes the directory's group and a new
 * directory inherits S_ISGID; a group-executable S_ISGID file made by a
 * caller outside that group, without CAP_FSETID, loses S_ISGID.
 */
int vfs_name_init_owner(const struct vfs_name *n)
{
    struct iattr ia = { 0 };
    stat_t dir;
    stat_t st;
    mode_t mode;
    mode_t want;
    int ret;

    if (inode_stat(name_dir(n), &dir) != 0 || !(dir.st_mode & S_ISGID) ||
        inode_stat(n->dentry->d_inode, &st) != 0)
        return 0;
    if (st.st_gid != dir.st_gid)
    {
        ia.ia_valid |= ATTR_GID;
        ia.ia_gid = dir.st_gid;
    }
    mode = st.st_mode & 07777;
    want = mode;
    if (S_ISDIR(st.st_mode))
        want |= S_ISGID;
    else if ((mode & (S_ISGID | S_IXGRP)) == (S_ISGID | S_IXGRP) &&
             !in_group_or_capable(ir0_current_cred(), &dir))
        want &= ~(mode_t)S_ISGID;
    if (want != mode)
    {
        ia.ia_valid |= ATTR_MODE;
        ia.ia_mode = want;
    }
    ret = ia.ia_valid ? inode_setattr(n->dentry->d_inode, &ia) : 0;
    /* A filesystem without owners has nothing to inherit. */
    return ret == -ENOSYS ? 0 : ret;
}

/* Make @path as the caller asks for it, with every check. */
static int make_name(const char *path, mode_t mode, dev_t rdev, const char *target)
{
    struct vfs_name n;
    int ret = vfs_name_get(path, LOOKUP_PERM | LOOKUP_LOCK, &n);

    if (ret == 0)
        ret = vfs_name_lock(&n);
    /* Linux filename_create(): "name/" can only be a new directory. */
    if (ret == 0 && n.slash && !S_ISDIR(mode) && !n.dentry->d_inode)
        ret = -ENOENT;
    if (ret == 0)
        ret = vfs_name_may_make(&n);
    if (ret == 0)
        ret = vfs_name_make(&n, mode, rdev, target);
    if (ret == 0 && !S_ISLNK(mode))
        ret = vfs_name_init_owner(&n);
    vfs_name_put(&n);
    return ret;
}

int vfs_mkdir(const char *path, int mode)
{
    return make_name(path, S_IFDIR | (mode & 07777), 0, NULL);
}

/*
 * Linux may_delete(): removing @n changes its directory, never the file. In a
 * sticky (+t) directory only the owner of the file, the owner of the directory
 * or CAP_FOWNER may (check_sticky(), EPERM). Last, the file must be a
 * directory when @isdir is set and must not be one otherwise.
 */
static int may_delete(const struct vfs_name *n, bool isdir)
{
    const struct ir0_task_cred *cred = ir0_current_cred();
    struct inode *inode = n->dentry->d_inode;
    stat_t dir;
    stat_t st;
    int ret = name_dir_writable(n, &dir);

    /* What a mount shows there is of another filesystem: not to be asked. */
    if (ret == 0 && !n->mounted)
        ret = inode_stat(inode, &st);
    if (ret != 0)
        return ret;
    if (!n->mounted && (dir.st_mode & S_ISVTX) && cred->euid != dir.st_uid &&
        !capable_wrt_inode(cred, &st, CAP_FOWNER) && cred->euid != st.st_uid)
        return -EPERM;
    if (isdir && !S_ISDIR(inode->i_mode))
        return -ENOTDIR;
    if (!isdir && S_ISDIR(inode->i_mode))
        return -EISDIR;
    if (n->mounted || is_local_mountpoint(n->dentry))
        return -EBUSY;
    /* An active swap file stays named until swapoff (Linux ETXTBSY). */
    return ir0_swap_path_busy(n->path) ? -ETXTBSY : 0;
}

/* Remove @n, locked. The caller did the checks. */
static int name_drop(struct vfs_name *n)
{
    struct inode *dir = name_dir(n);
    struct inode *inode = n->dentry->d_inode;
    int ret;

    fsnotify_prepare(inode, &n->gone);
    if (S_ISDIR(inode->i_mode))
    {
        /* Nothing is made in it any more. */
        dir_lock(inode);
        ret = inode_rmdir(dir, n->nd.last);
        if (ret == 0)
            d_drop_tree(n->dentry);
        dir_unlock(inode);
    }
    else
    {
        ret = inode_unlink(dir, n->nd.last);
        if (ret == 0)
            d_drop_tree(n->dentry);
    }
    if (ret != 0)
        n->gone.valid = 0;
    return ret;
}

int vfs_unlink(const char *path)
{
    struct vfs_name n;
    int ret = vfs_name_get(path, LOOKUP_PERM | LOOKUP_LOCK, &n);

    if (ret == 0 && n.nd.last_type != LAST_NORM)
        ret = -EISDIR;
    if (ret == 0)
        ret = vfs_name_lock(&n);
    if (ret == 0)
        ret = vfs_name_want_write(&n);
    if (ret == 0 && !n.dentry->d_inode)
        ret = -ENOENT;
    /* "name/" is a directory or ENOTDIR; unlink never removes one. */
    if (ret == 0 && n.slash)
        ret = S_ISDIR(n.dentry->d_inode->i_mode) ? -EISDIR : -ENOTDIR;
    if (ret == 0)
        ret = may_delete(&n, false);
    if (ret == 0)
        ret = name_drop(&n);
    vfs_name_put(&n);
    return ret;
}

/*
 * The inode @path names, a symlink itself, with a reference; with @writes, to
 * change it, the mount for mnt_drop_write().
 */
static int inode_at(const char *path, struct inode **out,
                    struct vfs_mount **writes)
{
    char *rpath __free(putname) = __getname();
    int ret;

    if (!rpath)
        return -ENOMEM;
    if (!path)
        return -EINVAL;
    ret = vfs_validate_path(path);
    if (ret != 0)
        return ret;
    vfs_resolve_dirs(path, rpath, VFS_PATH_MAX);
    return writes ? vfs_lookup_inode_write(rpath, out, writes)
                  : vfs_lookup_inode(rpath, out);
}

int sysctl_protected_hardlinks;

/* A file that others may name without a danger to its owner. */
static bool safe_hardlink_source(struct inode *inode, const stat_t *st)
{
    /* A setuid or setgid program would outlive its update. */
    if (!S_ISREG(st->st_mode) || (st->st_mode & S_ISUID) ||
        (st->st_mode & (S_ISGID | S_IXGRP)) == (S_ISGID | S_IXGRP))
        return false;
    return inode_permission(inode, ir0_current_cred(), st,
                            ACCESS_READ | ACCESS_WRITE) == 0;
}

/* Linux may_linkat(): may the caller give @inode one more name? */
static int may_linkat(struct inode *inode, const stat_t *st)
{
    if (!READ_ONCE(sysctl_protected_hardlinks) ||
        inode_owner_or_capable(ir0_current_cred(), st->st_uid) ||
        safe_hardlink_source(inode, st))
        return 0;
    return -EPERM;
}

int vfs_link(const char *oldpath, const char *newpath)
{
    struct inode *inode;
    int ret;

    if (!ir0_current_cred())
        return -ESRCH;
    ret = inode_at(oldpath, &inode, NULL);
    if (ret != 0)
        return ret;
    ret = vfs_link_inode(inode, newpath);
    iput(inode);
    if (ret == 0)
        fsnotify_change(oldpath, NULL, IN_ATTRIB);
    return ret;
}

int vfs_link_inode(struct inode *inode, const char *newpath)
{
    struct vfs_name n;
    stat_t st;
    int ret;

    if (!inode)
        return -EBADF;
    ret = vfs_name_get(newpath, LOOKUP_PERM | LOOKUP_LOCK, &n);
    if (ret == 0)
        ret = vfs_name_lock(&n);
    if (ret == 0 && n.slash && !n.dentry->d_inode)
        ret = -ENOENT;
    if (ret == 0)
        ret = vfs_name_may_make(&n);
    if (ret == 0 && n.nd.dentry->d_sb != inode->i_sb)
        ret = -EXDEV;
    if (ret == 0)
        ret = inode_stat(inode, &st);
    if (ret == 0)
        ret = may_linkat(inode, &st);
    if (ret == 0 && S_ISDIR(inode->i_mode))
        ret = -EPERM;
    /* Linux: a file that lost its last name stays nameless. */
    if (ret == 0 && st.st_nlink == 0 && !(inode->i_state & I_LINKABLE))
        ret = -ENOENT;
    if (ret == 0)
        ret = inode_link(inode, name_dir(&n), n.nd.last);
    if (ret == 0)
    {
        inode_state_change(inode, 0, I_ORPHAN | I_LINKABLE);
        d_drop_tree(n.dentry);
        n.made = true;
    }
    vfs_name_put(&n);
    return ret;
}

int vfs_symlink(const char *target, const char *linkpath)
{
    return target ? make_name(linkpath, S_IFLNK | 0777, 0, target) : -EINVAL;
}

int vfs_mknod(const char *path, mode_t mode, dev_t rdev)
{
    return make_name(path, mode, rdev, NULL);
}

int vfs_kern_mknod(const char *path, mode_t mode, dev_t rdev, uid_t uid,
                   gid_t gid)
{
    const struct iattr ia = {
        .ia_valid = ATTR_MODE | ATTR_UID | ATTR_GID,
        .ia_mode = mode & 07777, .ia_uid = uid, .ia_gid = gid
    };
    struct vfs_name n;
    stat_t st;
    int ret = vfs_name_get(path, LOOKUP_LOCK, &n);

    if (ret == 0)
        ret = vfs_name_lock(&n);
    if (ret == 0 && n.dentry->d_inode)
    {
        ret = inode_stat(n.dentry->d_inode, &st);
        if (ret == 0 && ((st.st_mode & S_IFMT) != (mode & S_IFMT) ||
                         (!S_ISDIR(mode) && st.st_rdev != rdev)))
            ret = -EEXIST;
    }
    else if (ret == 0)
    {
        ret = vfs_name_make(&n, mode, rdev, NULL);
    }
    if (ret == 0)
        ret = inode_setattr(n.dentry->d_inode, &ia);
    vfs_name_put(&n);
    return ret;
}

int vfs_kern_symlink(const char *target, const char *path)
{
    struct vfs_name n;
    int ret = vfs_name_get(path, LOOKUP_LOCK, &n);

    if (ret == 0)
        ret = vfs_name_lock(&n);
    if (ret == 0)
        ret = n.dentry->d_inode ? -EEXIST
                                : vfs_name_make(&n, S_IFLNK | 0777, 0, target);
    vfs_name_put(&n);
    return ret;
}

int vfs_kern_unlink(const char *path)
{
    struct vfs_name n;
    int ret = vfs_name_get(path, LOOKUP_LOCK, &n);

    if (ret == 0)
        ret = vfs_name_lock(&n);
    if (ret == 0)
        ret = n.dentry->d_inode && n.nd.last_type == LAST_NORM ? name_drop(&n)
                                                               : -ENOENT;
    vfs_name_put(&n);
    return ret;
}

int vfs_readlink(const char *path, char *buf, size_t buflen)
{
    int ret;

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
    {
        struct nameidata nd;

        ret = vfs_path_walk(path, 0, &nd);
        if (ret == 0)
            ret = inode_readlink(nd.dentry->d_inode, buf, buflen);
        vfs_path_release(&nd);
    }
    return ret;
}

/* Is there anything but "." and ".." in the directory @dir, locked? */
static int dir_has_entries(struct inode *dir)
{
    struct vfs_dirent *ents __free(kfree) = kmalloc(3 * sizeof(*ents));
    int found = 0;
    int n;
    int i;

    if (!ents)
        return -ENOMEM;
    n = dir->i_sb->i_op->readdir(dir, ents, 3);
    for (i = 0; i < n && !found; i++)
        found = strcmp(ents[i].name, ".") != 0 && strcmp(ents[i].name, "..") != 0;
    return n < 0 ? n : found;
}

/* May @old become @new, which may exist (Linux vfs_rename())? */
static int may_rename(const struct vfs_name *old, struct vfs_name *new)
{
    struct inode *inode = old->dentry->d_inode;
    struct inode *victim = new->dentry->d_inode;
    bool isdir = S_ISDIR(inode->i_mode);
    stat_t st;
    int ret;

    /* A directory cannot become its own descendant. */
    if (isdir && d_is_below(new->nd.dentry, old->dentry))
        return -EINVAL;
    if (!isdir && (old->slash || (new->slash && !victim)))
        return -ENOTDIR;
    ret = may_delete(old, isdir);
    if (ret == 0)
        ret = victim ? may_delete(new, isdir) : vfs_name_may_make(new);
    /* One that moves to another parent changes, for its ".." entry. */
    if (ret == 0 && isdir && name_dir(old) != name_dir(new))
    {
        ret = inode_stat(inode, &st);
        if (ret == 0 && inode_permission(inode, ir0_current_cred(), &st,
                                         ACCESS_WRITE) != 0)
            ret = -EACCES;
    }
    /* Nor replace one that holds it. */
    if (ret == 0 && victim && isdir &&
        d_is_below(old->nd.dentry, new->dentry))
        ret = -ENOTEMPTY;
    return ret;
}

/*
 * Move @old to @new, of the same mount and both locked, in place of what is
 * there. A directory that changes parent, for its "..", and one that is
 * replaced are locked too: neither is above the other.
 */
static int name_move(struct vfs_name *old, struct vfs_name *new)
{
    struct inode *inode = old->dentry->d_inode;
    struct inode *victim = new->dentry->d_inode;
    bool lock_moved = S_ISDIR(inode->i_mode) && name_dir(old) != name_dir(new);
    bool lock_victim = victim && S_ISDIR(victim->i_mode);
    int ret = 0;

    if (lock_moved)
        dir_lock(inode);
    if (lock_victim)
    {
        dir_lock(victim);
        ret = dir_has_entries(victim);
        if (ret > 0)
            ret = -ENOTEMPTY;
    }
    if (ret == 0)
        ret = inode_rename(name_dir(old), old->nd.last, name_dir(new),
                           new->nd.last);
    if (ret == 0)
        d_move(old->dentry, new->dentry);
    if (lock_victim)
        dir_unlock(victim);
    if (lock_moved)
        dir_unlock(inode);
    return ret;
}

/*
 * Lock the directories of @old and @new, of one filesystem (Linux
 * lock_rename()): the one above first, as every other operation does. Only
 * who has s_vfs_rename_mutex changes which is above.
 */
static int lock_rename(struct vfs_name *old, struct vfs_name *new)
{
    struct inode *first = name_dir(old);
    struct inode *second = name_dir(new);
    struct super_block *sb = first->i_sb;
    int ret;

    sb_ops_begin(sb);
    if (first == second)
    {
        dir_lock(first);
    }
    else
    {
        mutex_lock(&sb->s_vfs_rename_mutex);
        if (d_is_below(old->nd.dentry, new->nd.dentry) ||
            (!d_is_below(new->nd.dentry, old->nd.dentry) && second < first))
        {
            first = second;
            second = name_dir(old);
        }
        dir_lock(first);
        dir_lock(second);
    }
    ret = name_refresh(old);
    return ret != 0 ? ret : name_refresh(new);
}

static void unlock_rename(struct vfs_name *old, struct vfs_name *new)
{
    struct super_block *sb = name_dir(old)->i_sb;

    dir_unlock(name_dir(old));
    if (name_dir(old) != name_dir(new))
    {
        dir_unlock(name_dir(new));
        mutex_unlock(&sb->s_vfs_rename_mutex);
    }
    sb_ops_end(sb);
    name_unlocked(old);
    name_unlocked(new);
}

/*
 * vfs_rename - Linux rename(2) within one mount. An existing target is
 * replaced only by an object of the same kind: a non-directory over a
 * directory is EISDIR, a directory over a non-directory ENOTDIR, and a
 * directory over a non-empty directory ENOTEMPTY. Two names for the same
 * file leave both in place.
 */
static int rename_locked(struct vfs_name *old, struct vfs_name *new)
{
    int ret;

    if (!old->dentry->d_inode)
        return -ENOENT;
    ret = vfs_name_want_write(old);
    if (ret == 0)
        ret = may_rename(old, new);
    if (ret != 0)
        return ret;
    if (!old->nd.dentry->d_sb->i_op->rename)
        return -EPERM;
    return name_move(old, new);
}

static int rename_names(struct vfs_name *old, struct vfs_name *new)
{
    struct fsnotify_obj obj = { 0 };
    struct fsnotify_obj gone = { 0 };
    int ret;

    if (old->nd.mnt != new->nd.mnt)
        return -EXDEV;
    if (old->nd.last_type != LAST_NORM || new->nd.last_type != LAST_NORM)
        return -EBUSY;
    ret = lock_rename(old, new);
    /* Two names of one file both stay, and nobody hears of it. */
    if (ret == 0 && (!old->dentry->d_inode ||
                     old->dentry->d_inode != new->dentry->d_inode))
    {
        if (!old->mounted)
            fsnotify_prepare(old->dentry->d_inode, &obj);
        if (!new->mounted)
            fsnotify_prepare(new->dentry->d_inode, &gone);
        ret = rename_locked(old, new);
        if (ret != 0)
            obj.valid = 0;
    }
    unlock_rename(old, new);
    fsnotify_move(old->path, new->path, &obj, &gone);
    return ret;
}

int vfs_rename(const char *oldpath, const char *newpath)
{
    struct vfs_name old;
    struct vfs_name new = { 0 };
    int ret = vfs_name_get(oldpath, LOOKUP_PERM, &old);

    if (ret == 0)
        ret = vfs_name_get(newpath, LOOKUP_PERM, &new);
    if (ret == 0)
        ret = rename_names(&old, &new);
    vfs_name_put(&new);
    vfs_name_put(&old);
    return ret;
}

int vfs_rmdir(const char *path)
{
    struct vfs_name n;
    int ret = vfs_name_get(path, LOOKUP_PERM | LOOKUP_LOCK, &n);

    /* Linux do_rmdir(): what has no name of its own cannot lose it. */
    if (ret == 0 && n.nd.last_type == LAST_DOTDOT)
        ret = -ENOTEMPTY;
    if (ret == 0 && n.nd.last_type == LAST_DOT)
        ret = -EINVAL;
    if (ret == 0 && n.nd.last_type == LAST_ROOT)
        ret = -EBUSY;
    if (ret == 0)
        ret = vfs_name_lock(&n);
    if (ret == 0)
        ret = vfs_name_want_write(&n);
    if (ret == 0 && !n.dentry->d_inode)
        ret = -ENOENT;
    if (ret == 0)
        ret = may_delete(&n, true);
    if (ret == 0)
        ret = name_drop(&n);
    vfs_name_put(&n);
    return ret;
}

int vfs_iterate_dir(struct vfs_file *f, struct vfs_dirent *entries, int max)
{
    int ret;

    if (!f->f_dentry)
        return -ENOTDIR;
    dir_lock_shared(f->inode);
    ret = d_is_dead(f->f_dentry) ? -ENOENT : inode_readdir(f->inode, entries, max);
    dir_unlock_shared(f->inode);
    return ret;
}

int vfs_readdir(const char *path, struct vfs_dirent *entries, int max)
{
    char *rpath __free(putname) = __getname();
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

    struct nameidata nd;
    struct inode *dir;
    stat_t st;

    ret = vfs_path_walk(path, LOOKUP_FOLLOW, &nd);
    if (ret == 0)
    {
        dir = nd.dentry->d_inode;
        ret = inode_stat(dir, &st);
        if (ret == 0 && !S_ISDIR(st.st_mode))
            ret = -ENOTDIR;
        /* Listing a directory reads it; search only lets a path go through. */
        if (ret == 0)
            ret = inode_permission(dir, ir0_current_cred(), &st, ACCESS_READ);
        if (ret == 0)
        {
            dir_lock_shared(dir);
            ret = inode_readdir(dir, entries, max);
            dir_unlock_shared(dir);
        }
    }
    vfs_path_release(&nd);
    return ret;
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
        ((mode & S_IXGRP) || !in_group_or_capable(cred, st)))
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
        !capable_wrt_inode(cred, st, CAP_CHOWN))
        return -EPERM;
    if (group != (gid_t)-1 &&
        !(is_owner && (group == st->st_gid || cred_in_group(cred, group))) &&
        !capable_wrt_inode(cred, st, CAP_CHOWN))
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
    if (!in_group_or_capable(cred, st))
        *mode &= ~(mode_t)S_ISGID;
    return 0;
}

int vfs_setattr(const char *path, const struct iattr *ia)
{
    struct inode *inode;
    int ret = vfs_lookup_inode(path, &inode);

    if (ret != 0)
        return ret;
    ret = inode_setattr(inode, ia);
    iput(inode);
    if (ret == 0)
        fsnotify_change(path, NULL, IN_ATTRIB);
    return ret;
}

/* chown(2) of @inode, whose attributes stay while they are judged. */
static int chown_locked(struct inode *inode, uid_t owner, gid_t group)
{
    const struct ir0_task_cred *cred = ir0_current_cred();
    struct iattr ia = { 0 };
    stat_t st;
    int ret;

    if (!cred)
        return -ESRCH;
    ret = inode_stat(inode, &st);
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
    return inode_setattr(inode, &ia);
}

static int chown_inode(struct inode *inode, uid_t owner, gid_t group)
{
    int ret;

    inode_lock(inode);
    ret = chown_locked(inode, owner, group);
    inode_unlock(inode);
    return ret;
}

/* chmod(2) of @inode, in the same way: the set-id bits are of its owner. */
static int chmod_locked(struct inode *inode, mode_t mode)
{
    struct iattr ia = { .ia_valid = ATTR_MODE };
    stat_t st;
    int ret;

    if (!ir0_current_cred())
        return -ESRCH;
    ret = inode_stat(inode, &st);
    if (ret == 0)
        ret = chmod_prepare(ir0_current_cred(), &st, &mode);
    if (ret != 0)
        return ret;
    ia.ia_mode = mode & 07777;
    return inode_setattr(inode, &ia);
}

static int chmod_inode(struct inode *inode, mode_t mode)
{
    int ret;

    inode_lock(inode);
    ret = chmod_locked(inode, mode);
    inode_unlock(inode);
    return ret;
}

int vfs_chown(const char *path, uid_t owner, gid_t group)
{
    struct vfs_mount *mnt;
    struct inode *inode;
    int ret = inode_at(path, &inode, &mnt);

    if (ret != 0)
        return ret;
    ret = chown_inode(inode, owner, group);
    iput(inode);
    mnt_drop_write(mnt);
    if (ret == 0)
        fsnotify_change(path, NULL, IN_ATTRIB);
    return ret;
}

int vfs_chmod(const char *path, mode_t mode)
{
    struct vfs_mount *mnt;
    struct inode *inode;
    int ret = inode_at(path, &inode, &mnt);

    if (ret != 0)
        return ret;
    ret = chmod_inode(inode, mode);
    iput(inode);
    mnt_drop_write(mnt);
    if (ret == 0)
        fsnotify_change(path, NULL, IN_ATTRIB);
    return ret;
}

int vfs_fchown(struct vfs_file *f, uid_t owner, gid_t group)
{
    int ret;

    if (!f)
        return -EBADF;
    if (!f->inode)
        return vfs_chown(f->path, owner, group);
    ret = mnt_want_write(f->f_mnt);
    if (ret != 0)
        return ret;
    ret = chown_inode(f->inode, owner, group);
    mnt_drop_write(f->f_mnt);
    if (ret == 0)
        fsnotify_change(f->path, f->inode, IN_ATTRIB);
    return ret;
}

int vfs_fchmod(struct vfs_file *f, mode_t mode)
{
    int ret;

    if (!f)
        return -EBADF;
    if (!f->inode)
        return vfs_chmod(f->path, mode);
    ret = mnt_want_write(f->f_mnt);
    if (ret != 0)
        return ret;
    ret = chmod_inode(f->inode, mode);
    mnt_drop_write(f->f_mnt);
    if (ret == 0)
        fsnotify_change(f->path, f->inode, IN_ATTRIB);
    return ret;
}

int vfs_truncate_inode(const char *path, struct inode *inode, size_t length)
{
    process_t *curr = process_get_current();
    int ret;

    /* Linux inode_newsize_ok(): growing past RLIMIT_FSIZE is SIGXFSZ, EFBIG. */
    if (curr && length > curr->rlimits[IR0_RLIMIT_FSIZE].rlim_cur)
    {
        (void)send_signal(curr->task.pid, SIGXFSZ);
        return -EFBIG;
    }
    ret = inode_text_busy(inode) ? -ETXTBSY : inode_truncate(inode, length);
    if (ret == 0)
        fsnotify_change(path, inode, IN_MODIFY);
    return ret;
}

/* truncate(2) but for the pages mapped past the end, which want no lock. */
static int truncate_file(const char *path, size_t length, struct inode **inode)
{
    struct vfs_mount *writes = NULL;
    struct nameidata nd;
    stat_t st;
    int ret = vfs_validate_path(path);

    if (ret != 0)
        return ret;
    if (!ir0_current_cred())
        return -ESRCH;
    ret = vfs_path_walk(path, LOOKUP_FOLLOW | LOOKUP_PERM, &nd);
    if (ret == 0)
        ret = inode_stat(nd.dentry->d_inode, &st);
    if (ret == 0 && S_ISDIR(st.st_mode))
        ret = -EISDIR;
    if (ret == 0 && inode_permission(nd.dentry->d_inode, ir0_current_cred(),
                                     &st, ACCESS_WRITE) != 0)
        ret = -EACCES;
    if (ret == 0)
        ret = mnt_want_write(nd.mnt);
    if (ret == 0)
    {
        writes = nd.mnt;
        ret = vfs_truncate_inode(nd.path, nd.dentry->d_inode, length);
    }
    if (ret == 0)
    {
        *inode = nd.dentry->d_inode;
        ihold(*inode);
    }
    mnt_drop_write(writes);
    vfs_path_release(&nd);
    return ret;
}

int vfs_truncate(const char *path, size_t length)
{
    struct inode *inode = NULL;
    int ret = truncate_file(path, length, &inode);

    if (ret == 0)
        filemap_unmap_truncated(inode, length);
    iput(inode);
    return ret;
}

/*
 * Who may set the times (Linux may_setattr(), setattr_prepare()): the owner
 * or CAP_FOWNER any, and whoever may write the file both to now (@now).
 */
static int utimens_permitted(struct inode *inode,
                             const struct ir0_task_cred *cred,
                             const stat_t *st, bool now)
{
    if (inode_owner_or_capable(cred, st->st_uid))
        return 0;
    if (!now)
        return -EPERM;
    return inode_permission(inode, cred, st, ACCESS_WRITE);
}

/* What @times asks of an inode at @st; *@now: both are the current time. */
static int utimens_attr(const struct timespec times[2], struct iattr *ia,
                        bool *now)
{
    struct timespec *const set[2] = { &ia->ia_atime, &ia->ia_mtime };
    const unsigned int attr[2] = { ATTR_ATIME, ATTR_MTIME };
    int i;

    *now = true;
    for (i = 0; i < 2; i++)
    {
        long nsec = times ? times[i].tv_nsec : IR0_UTIME_NOW;

        if (nsec == IR0_UTIME_NOW)
        {
            set[i]->tv_sec = clock_get_current_time();
            ia->ia_valid |= attr[i];
            continue;
        }
        *now = false;
        if (nsec == IR0_UTIME_OMIT)
            continue;
        if (nsec < 0 || nsec >= 1000000000L)
            return -EINVAL;
        *set[i] = times[i];
        ia->ia_valid |= attr[i];
    }
    return 0;
}

int vfs_utimens(const char *path, const struct timespec times[2])
{
    const struct ir0_task_cred *cred = ir0_current_cred();
    struct iattr ia = { 0 };
    struct vfs_mount *mnt;
    struct inode *inode;
    stat_t st;
    bool now;
    int ret;

    if (!cred)
        return -ESRCH;
    ret = inode_at(path, &inode, &mnt);
    if (ret != 0)
        return ret;
    ret = utimens_attr(times, &ia, &now);
    /* Linux vfs_utimes(): to keep both is to do nothing. */
    if (ret == 0 && ia.ia_valid != 0)
    {
        inode_lock(inode);
        ret = inode_stat(inode, &st);
        if (ret == 0)
            ret = utimens_permitted(inode, cred, &st, now);
        if (ret == 0)
            ret = inode_setattr(inode, &ia);
        inode_unlock(inode);
        if (ret == 0)
            fsnotify_change(path, NULL, IN_ATTRIB);
    }
    iput(inode);
    mnt_drop_write(mnt);
    return ret;
}
