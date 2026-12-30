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
#include <ir0/err.h>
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
 * on the kernel stack, so they live on the heap for one walk.
 */
struct nd_walk
{
    /* The components still to walk: the name, then symlink bodies. */
    char todo[VFS_PATH_MAX];
    char target[VFS_PATH_MAX];
    /* vfs_name_path() */
    char name[VFS_PATH_MAX];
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

/* Did a name or a mount change since the walk without references began? */
static int nd_stale(const struct nameidata *nd)
{
    return d_seq_retry(nd->d_seq) || mount_seq_retry(nd->m_seq);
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

/* @path of a walk without references gets them, or nothing. */
static bool nd_legitimize(struct vfs_mount **mnt, struct dentry **dentry)
{
    if (*dentry && dget_rcu(*dentry))
    {
        (void)mntget(*mnt);
        return true;
    }
    *dentry = NULL;
    *mnt = NULL;
    return false;
}

/*
 * The walk goes on with references, to where it stands and to the root of the
 * task: for what sleeps. -ECHILD: from the beginning (Linux try_to_unlazy()).
 */
static int nd_unlazy(struct nameidata *nd)
{
    bool rooted = nd->root.dentry != NULL;
    int stale = !nd_legitimize(&nd->mnt, &nd->dentry);

    stale |= nd_legitimize(&nd->root.mnt, &nd->root.dentry) != rooted;
    smp_mb(); /* mount_write_lock() */
    stale |= nd_stale(nd);
    nd->rcu = 0;
    rcu_read_unlock();
    return stale ? -ECHILD : 0;
}

/* The walk goes on in @d, the root of the mount @m unless that is NULL. */
static void nd_enter(struct nameidata *nd, struct dentry *d, struct vfs_mount *m)
{
    nd_put(nd, nd->dentry, m ? nd->mnt : NULL);
    nd->dentry = d;
    if (m)
        nd->mnt = m;
}

/* The root of the caller's namespace, with a reference but in an RCU walk. */
static int nd_ns_root(const struct nameidata *nd, struct path *out)
{
    out->mnt = nd->rcu ? root_mnt_rcu() : root_mnt();
    out->dentry = out->mnt ? out->mnt->mnt_root : NULL;
    if (!nd->rcu)
        dget(out->dentry);
    return out->dentry ? 0 : -ENODEV;
}

/* An absolute link: back to the root of the task (Linux nd_jump_root()). */
static int nd_jump_root(struct nameidata *nd)
{
    struct path root = nd->root;
    int ret = 0;

    if (nd->flags & LOOKUP_BENEATH)
        return -EXDEV;
    if (!root.dentry)
        ret = nd_ns_root(nd, &root);
    else if (!nd->rcu)
        path_get(&root);
    if (ret == 0 && (nd->flags & LOOKUP_NO_XDEV) && root.mnt != nd->mnt)
    {
        nd_put(nd, root.dentry, root.mnt);
        return -EXDEV;
    }
    if (ret == 0)
        nd_enter(nd, root.dentry, root.mnt);
    else
        nd_put(nd, NULL, root.mnt);
    return ret;
}

/*
 * Where @name begins (Linux path_init()): at @dir. TASK_PATH is the root of
 * the task for "/name" and its cwd for others, NULL the root of the namespace.
 * That is the root of a scoped walk, for "/name" too.
 */
static int nd_start(struct nameidata *nd, const struct path *dir,
                    const char *name)
{
    const bool scoped = (nd->flags & LOOKUP_IS_SCOPED) != 0;
    struct path pwd;
    struct path start = { 0 };
    int ret = 0;

    if (nd->rcu)
        task_fs_paths_rcu(&nd->root, &pwd);
    else
        task_fs_paths(&nd->root, &pwd);
    if (dir && dir != TASK_PATH)
        start = *dir;
    else if (dir)
        start = name[0] == '/' && !scoped ? nd->root : pwd;
    if (scoped)
    {
        nd_put(nd, nd->root.dentry, nd->root.mnt);
        nd->root = start;
        if (!nd->rcu)
            path_get(&nd->root);
    }
    if (!start.dentry)
        ret = nd_ns_root(nd, &start);
    else if (!nd->rcu)
        path_get(&start);
    nd->mnt = start.mnt;
    nd->dentry = start.dentry;
    nd_put(nd, pwd.dentry, pwd.mnt);
    if (ret == 0 && (nd->flags & LOOKUP_BENEATH) && name[0] == '/')
        ret = -EXDEV;
    return ret;
}

/*
 * Is @d, of the filesystem of @m, in what that mount shows? A bind mount shows
 * a part, which a rename can take a directory out of (Linux path_connected()).
 */
static bool path_connected(const struct vfs_mount *m, const struct dentry *d)
{
    if (!READ_ONCE(m->mnt_root->d_parent))
        return true;
    while (d && d != m->mnt_root)
        d = READ_ONCE(d->d_parent);
    return d != NULL;
}

/*
 * ".." of @path, an RCU reader's: the directory above, out of the mounts whose
 * root it is and into what is mounted there. The root of the task and that of
 * the namespace have none. -ENOENT where the mount does not show it. Who walks
 * sees to it that nothing changed.
 */
static int path_dotdot(const struct path *root, struct path *path)
{
    struct vfs_mount *m = path->mnt;
    struct dentry *d = path->dentry;
    struct vfs_mount *over;

    for (;;)
    {
        struct vfs_mount *parent = READ_ONCE(m->mnt_parent);
        struct dentry *at = READ_ONCE(m->mnt_mountpoint);

        if (m == root->mnt && d == root->dentry)
            return 0;
        if (d != m->mnt_root)
            break;
        if (!parent || !at)
            return 0;
        d = at;
        m = parent;
    }
    d = READ_ONCE(d->d_parent);
    if (!d)
        return 0;
    if (!path_connected(m, d))
        return -ENOENT;
    over = lookup_mnt_rcu(m, d);
    path->mnt = over ? over : m;
    path->dentry = over ? over->mnt_root : d;
    return 0;
}

/* Whether openat2(2) lets ".." of the walk lead to @to: 0 or -EXDEV. */
static int nd_dotdot_allowed(const struct nameidata *nd, const struct path *to)
{
    if ((nd->flags & LOOKUP_BENEATH) && to->mnt == nd->mnt &&
        to->dentry == nd->dentry)
        return -EXDEV;
    return (nd->flags & LOOKUP_NO_XDEV) && to->mnt != nd->mnt ? -EXDEV : 0;
}

static int nd_dotdot(struct nameidata *nd)
{
    struct path path;
    unsigned int m_seq;
    unsigned int d_seq;
    bool ok;
    int ret;

    if (nd->rcu)
    {
        path.mnt = nd->mnt;
        path.dentry = nd->dentry;
        ret = path_dotdot(&nd->root, &path);
        if (ret == 0)
            ret = nd_dotdot_allowed(nd, &path);
        nd->mnt = path.mnt;
        nd->dentry = path.dentry;
        return ret;
    }
    do
    {
        path.mnt = nd->mnt;
        path.dentry = nd->dentry;
        rcu_read_lock();
        m_seq = mount_seq_begin();
        d_seq = d_seq_begin();
        ret = path_dotdot(&nd->root, &path);
        ok = nd_legitimize(&path.mnt, &path.dentry);
        smp_mb(); /* mount_write_lock() */
        ok = !d_seq_retry(d_seq) && !mount_seq_retry(m_seq) && ok;
        rcu_read_unlock();
        if (!ok)
            path_put(&path);
    } while (!ok);
    if (ret == 0)
        ret = nd_dotdot_allowed(nd, &path);
    nd_enter(nd, path.dentry, path.mnt);
    /*
     * A rename or a mount since the walk began may have taken it past its root
     * without meeting that (Linux handle_dots()).
     */
    if (ret == 0 && (nd->flags & LOOKUP_IS_SCOPED) && nd_stale(nd))
        ret = -EAGAIN;
    return ret;
}

/* Linux may_lookup(): search permission on the current directory. */
static int nd_may_lookup(struct nameidata *nd)
{
    const struct ir0_task_cred *cred = ir0_current_cred();
    struct inode *dir = nd->dentry->d_inode;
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
 * symlink body w->target followed by @rest.
 */
static int nd_splice(struct nameidata *nd, const char *rest)
{
    char *todo = nd->w->todo;
    const char *target = nd->w->target;
    size_t tlen = strlen(target);
    size_t rlen = strlen(rest);
    /* A separator only before a rest: "target/" would name a directory. */
    size_t sep = rlen ? 1 : 0;

    if (tlen == 0)
        return -ENOENT;
    if (tlen + sep + rlen >= VFS_PATH_MAX)
        return -ENAMETOOLONG;
    memmove(todo + tlen + sep, rest, rlen + 1);
    memcpy(todo, target, tlen);
    if (sep)
        todo[tlen] = '/';
    return target[0] == '/' ? nd_jump_root(nd) : 0;
}

/* The mount on @d, which the walk met in its directory, or NULL. */
static struct vfs_mount *nd_mounted(const struct nameidata *nd,
                                    const struct dentry *d)
{
    struct vfs_mount *m;

    if (!d_mountpoint(d))
        return NULL;
    m = nd->rcu ? lookup_mnt_rcu(nd->mnt, d) : lookup_mnt(nd->mnt, d);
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
        *child = d_lookup_rcu(nd->dentry, name, len, nd->d_seq);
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
    ret = lookup_child(nd->dentry, name, len, nd->flags, &d);
    if (ret != 0)
        return ret;
    *mnt = nd_mounted(nd, d);
    *child = *mnt ? dget((*mnt)->mnt_root) : d;
    if (*mnt)
        dput(d);
    return 0;
}

/*
 * Where the magic link @link leads, with @rest still to walk; 1 for one that
 * goes by its text (Linux nd_jump_link()).
 */
static int nd_jump_link(struct nameidata *nd, struct inode *link,
                        const char *rest)
{
    const struct inode_operations *op = link->i_sb->i_op;
    struct path to = { 0 };
    int ret = op->jump_link ? op->jump_link(link, &to, &nd->file) : 1;

    if (ret != 0)
        return ret;
    if (nd->flags & LOOKUP_NO_MAGICLINKS)
        ret = -ELOOP;
    else if ((nd->flags & LOOKUP_IS_SCOPED) ||
             ((nd->flags & LOOKUP_NO_XDEV) && to.mnt != nd->mnt))
        ret = -EXDEV;
    /* What is nowhere in the tree is no directory. */
    else if (*rest && (nd->file || !S_ISDIR(to.dentry->d_inode->i_mode)))
        ret = -ENOTDIR;
    if (ret != 0)
    {
        path_put(&to);
        return ret;
    }
    memmove(nd->w->todo, rest, strlen(rest) + 1);
    if (!nd->file)
        nd_enter(nd, to.dentry, to.mnt);
    return 0;
}

/* Read the link @link and go on with what it says and @rest. It lets go of it. */
static int nd_follow(struct nameidata *nd, struct dentry *link,
                     struct vfs_mount *m, const char *rest)
{
    bool text;
    int ret;

    if (++nd->links > VFS_MAXSYMLINKS || (nd->flags & LOOKUP_NO_SYMLINKS))
        ret = -ELOOP;
    else if (nd->flags & LOOKUP_CACHED)
        ret = -EAGAIN;
    else
        ret = nd_jump_link(nd, link->d_inode, rest);
    text = ret == 1;
    nd->last_type = LAST_ROOT;
    nd->last[0] = '\0';
    if (text)
        ret = inode_readlink(link->d_inode, nd->w->target, VFS_PATH_MAX);
    nd_put(nd, link, m);
    if (!text)
        return ret;
    if (ret < 0)
        return ret;
    return ret >= VFS_PATH_MAX ? -ENAMETOOLONG : nd_splice(nd, rest);
}

/* Linux link_path_walk(): from where @nd stands along w->todo. */
static int nd_walk_names(struct nameidata *nd)
{
    const unsigned int flags = nd->flags;
    const char *p = nd->w->todo;
    struct dentry *child;
    struct vfs_mount *m;
    struct inode *inode;
    int ret;

    for (;;)
    {
        const char *name;
        const char *end;
        size_t len;
        int is_last;
        int slash;
        int follow;

        while (*p == '/')
            p++;
        /* The walk ended on a directory ("/", "" or a trailing ".."). */
        if (*p == '\0')
            return 0;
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
            return ret;
        if (len > VFS_NAME_MAX)
            return -ENAMETOOLONG;
        if (len == 1 && name[0] == '.')
        {
            nd->last_type = LAST_DOT;
            continue;
        }
        if (len == 2 && name[0] == '.' && name[1] == '.')
        {
            nd->last_type = LAST_DOTDOT;
            ret = nd_dotdot(nd);
            if (ret != 0)
                return ret;
            continue;
        }
        if (is_last && (flags & LOOKUP_PARENT))
        {
            memcpy(nd->last, name, len);
            nd->last[len] = '\0';
            nd->last_slash = *end == '/';
            nd->last_type = LAST_NORM;
            return 0;
        }
        for (;;)
        {
            ret = nd_step(nd, name, len, &m, &child);
            if (ret != 0)
                return ret;
            if (m && (flags & LOOKUP_NO_XDEV))
            {
                nd_put(nd, child, m);
                return -EXDEV;
            }
            inode = child->d_inode;
            follow = inode && S_ISLNK(inode->i_mode) &&
                     (!is_last || slash || (flags & LOOKUP_FOLLOW));
            if (!follow || !nd->rcu)
                break;
            /* Its target may have to come from the disk. */
            ret = nd_unlazy(nd);
            if (ret != 0)
                return ret;
        }
        if (follow)
        {
            /* The target keeps the trailing slash: it too is a directory. */
            ret = nd_follow(nd, child, m, slash ? end : p);
            if (ret != 0 || nd->file)
                return ret;
            p = nd->w->todo;
            continue;
        }
        if ((!is_last && !inode) ||
            ((!is_last || slash) && inode && !S_ISDIR(inode->i_mode)))
        {
            nd_put(nd, child, m);
            return inode ? -ENOTDIR : -ENOENT;
        }
        nd_enter(nd, child, m);
        if (is_last)
            return 0;
    }
}

static int path_walk(const struct path *dir, const char *name,
                     unsigned int flags, struct nameidata *nd)
{
    int ret;

    memset(nd, 0, offsetof(struct nameidata, last));
    nd->last[0] = '\0';
    nd->last_type = LAST_ROOT;
    nd->flags = flags;
    /* Relative to nothing: a relative name is on no filesystem. */
    if (!name || (!dir && name[0] != '/'))
        return -ENODEV;
    if (strlen(name) >= VFS_PATH_MAX)
        return -ENAMETOOLONG;
    nd->w = nd_walk_get();
    if (!nd->w)
        return -ENOMEM;
    memcpy(nd->w->todo, name, strlen(name) + 1);
    if (flags & LOOKUP_RCU)
    {
        rcu_read_lock();
        nd->rcu = 1;
    }
    nd->m_seq = mount_seq_begin();
    nd->d_seq = d_seq_begin();
    ret = nd_start(nd, dir, name);
    if (ret == 0)
        ret = nd_walk_names(nd);
    if (nd->rcu)
    {
        /* An error: is it one of names and mounts that go together? */
        int stale = ret != 0 && nd_stale(nd);

        /*
         * Who goes on from here (vfs_name_follow()) asks for the root of the
         * task again; that of a scoped walk stays.
         */
        if (ret != 0 || !(flags & LOOKUP_IS_SCOPED))
        {
            nd->root.mnt = NULL;
            nd->root.dentry = NULL;
        }
        if (ret == 0)
        {
            ret = nd_unlazy(nd);
        }
        else
        {
            nd->rcu = 0;
            rcu_read_unlock();
            nd->mnt = NULL;
            nd->dentry = NULL;
        }
        if (stale)
            ret = -ECHILD;
    }
    /* A free name is a result too, for who makes it. */
    if (ret == 0)
        return nd->dentry->d_inode ? 0 : -ENOENT;
    dput(nd->dentry);
    nd->dentry = NULL;
    mntput(nd->mnt);
    nd->mnt = NULL;
    return ret;
}

int vfs_path_walk(const struct path *dir, const char *name, unsigned int flags,
                  struct nameidata *nd)
{
    int ret = path_walk(dir, name, flags | LOOKUP_RCU, nd);

    if (ret != -ECHILD)
        return ret;
    vfs_path_release(nd);
    return path_walk(dir, name, flags, nd);
}

void vfs_path_release(struct nameidata *nd)
{
    dput(nd->dentry);
    nd->dentry = NULL;
    mntput(nd->mnt);
    nd->mnt = NULL;
    path_put(&nd->root);
    if (nd->file)
        fput(nd->file);
    nd->file = NULL;
    nd_walk_put(nd->w);
    nd->w = NULL;
}

int filename_lookup(const struct path *dir, const char *name,
                    unsigned int flags, struct path *out)
{
    struct nameidata nd;
    int ret = vfs_path_walk(dir, name, flags, &nd);

    out->mnt = NULL;
    out->dentry = NULL;
    if (ret == 0 && nd.file)
    {
        ret = -ENOENT;
    }
    else if (ret == 0)
    {
        out->dentry = nd.dentry;
        out->mnt = nd.mnt;
        nd.dentry = NULL;
        nd.mnt = NULL;
    }
    vfs_path_release(&nd);
    return ret;
}

int kern_path(const char *path, struct path *out)
{
    return filename_lookup(NULL, path, LOOKUP_FOLLOW, out);
}

/* ------------------------------------------------------------------ */
/*  Path operations                                                    */
/* ------------------------------------------------------------------ */

int vfs_stat(const char *path, stat_t *buf)
{
    struct path file;
    int ret;

    if (!path || !buf)
        return -EINVAL;
    memset(buf, 0, sizeof(*buf));
    ret = filename_lookup(NULL, path, 0, &file);
    if (ret == 0)
        ret = inode_stat(file.dentry->d_inode, buf);
    path_put(&file);
    return ret;
}

int vfs_permission(const struct path *file, int access,
                   const struct ir0_task_cred *cred)
{
    struct inode *inode = file->dentry->d_inode;
    stat_t st;
    int ret;

    if (!cred)
        return -ESRCH;
    ret = inode_stat(inode, &st);
    if (ret == 0 && access != 0 &&
        inode_permission(inode, cred, &st, access) != 0)
        ret = -EACCES;
    return ret;
}

/* What @n is, its directory found. */
static int name_find(struct vfs_name *n)
{
    int ret = 0;

    if (n->nd.last_type != LAST_NORM)
    {
        n->dentry = dget(n->nd.dentry);
        return 0;
    }
    n->slash |= n->nd.last_slash;
    /* What has a mount on it is cached, where anything is. */
    if ((n->nd.flags & LOOKUP_LOCK) && !(n->nd.dentry->d_sb->s_flags & SB_NOCACHE))
        n->dentry = d_lookup(n->nd.dentry, n->nd.last, strlen(n->nd.last));
    else
        ret = lookup_child(n->nd.dentry, n->nd.last, strlen(n->nd.last),
                           n->nd.flags, &n->dentry);
    if (ret != 0 || !n->dentry)
        return ret;
    n->mounted = lookup_mnt(n->nd.mnt, n->dentry);
    if (n->mounted)
    {
        dput(n->dentry);
        n->dentry = dget(n->mounted->mnt_root);
    }
    return n->mounted && (n->nd.flags & LOOKUP_NO_XDEV) ? -EXDEV : 0;
}

int vfs_name_get(const struct path *dir, const char *name, unsigned int flags,
                 struct vfs_name *n)
{
    int ret;

    memset(n, 0, sizeof(*n));
    if (!name)
        return -EINVAL;
    if (!ir0_current_cred())
        return -ESRCH;
    ret = vfs_path_walk(dir, name, flags | LOOKUP_PARENT, &n->nd);
    return ret != 0 ? ret : name_find(n);
}

int vfs_name_follow(struct vfs_name *n)
{
    struct dentry *link = n->dentry;
    struct vfs_mount *m = n->mounted;
    int ret;

    n->dentry = NULL;
    n->mounted = NULL;
    if (!n->nd.root.dentry)
        (void)get_fs_root(process_get_current(), &n->nd.root);
    ret = nd_follow(&n->nd, link, m, "");
    if (ret != 0 || n->nd.file)
        return ret;
    ret = nd_walk_names(&n->nd);
    return ret != 0 ? ret : name_find(n);
}

const char *vfs_name_path(const struct vfs_name *n)
{
    const struct path dir = { .mnt = n->nd.mnt, .dentry = n->nd.dentry };
    char *name = n->nd.w->name;
    size_t last = strlen(n->nd.last);
    int len = d_absolute_path(&dir, name, VFS_PATH_MAX);

    if (len < 0 || last == 0)
        return len < 0 ? ERR_PTR(len) : name;
    if (len == 1)
        len = 0;
    if ((size_t)len + 1 + last >= VFS_PATH_MAX)
        return ERR_PTR(-ENAMETOOLONG);
    name[len] = '/';
    memcpy(name + len + 1, n->nd.last, last + 1);
    return name;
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
        fsnotify_create(name_dir(n), n->nd.last, n->dentry->d_inode);
    n->made = false;
    if (n->gone.valid)
    {
        /* The file goes with its last name, before anybody hears of it. */
        dput(n->dentry);
        n->dentry = NULL;
        fsnotify_remove(name_dir(n), n->nd.last, &n->gone);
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

/* Make @name as the caller asks for it, with every check. */
static int make_name(const struct path *dir, const char *name, mode_t mode,
                     dev_t rdev, const char *target)
{
    struct vfs_name n;
    int ret = vfs_name_get(dir, name, LOOKUP_PERM | LOOKUP_LOCK, &n);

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

int vfs_mkdir(const struct path *dir, const char *name, int mode)
{
    return make_name(dir, name, S_IFDIR | (mode & 07777), 0, NULL);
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
    /* An active swap file stays named until swapoff (Linux vfs_unlink()). */
    return (inode->i_state & I_SWAPFILE) ? -EPERM : 0;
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

int vfs_unlink(const struct path *dir, const char *name)
{
    struct vfs_name n;
    int ret = vfs_name_get(dir, name, LOOKUP_PERM | LOOKUP_LOCK, &n);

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

int vfs_link_inode(struct inode *inode, const struct path *dir,
                   const char *name)
{
    struct vfs_name n;
    stat_t st;
    int ret;

    if (!inode)
        return -EBADF;
    ret = vfs_name_get(dir, name, LOOKUP_PERM | LOOKUP_LOCK, &n);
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

int vfs_symlink(const char *target, const struct path *dir, const char *name)
{
    return target ? make_name(dir, name, S_IFLNK | 0777, 0, target) : -EINVAL;
}

int vfs_mknod(const struct path *dir, const char *name, mode_t mode,
              dev_t rdev)
{
    return make_name(dir, name, mode, rdev, NULL);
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
    int ret = vfs_name_get(NULL, path, LOOKUP_LOCK, &n);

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
    int ret = vfs_name_get(NULL, path, LOOKUP_LOCK, &n);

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
    int ret = vfs_name_get(NULL, path, LOOKUP_LOCK, &n);

    if (ret == 0)
        ret = vfs_name_lock(&n);
    if (ret == 0)
        ret = n.dentry->d_inode && n.nd.last_type == LAST_NORM ? name_drop(&n)
                                                               : -ENOENT;
    vfs_name_put(&n);
    return ret;
}

int vfs_readlink(const struct path *link, char *buf, size_t buflen)
{
    return inode_readlink(link->dentry->d_inode, buf, buflen);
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
    fsnotify_move(name_dir(old), old->nd.last, name_dir(new), new->nd.last,
                  &obj, &gone);
    return ret;
}

int vfs_rename(const struct path *olddir, const char *oldname,
               const struct path *newdir, const char *newname)
{
    struct vfs_name old;
    struct vfs_name new = { 0 };
    int ret = vfs_name_get(olddir, oldname, LOOKUP_PERM, &old);

    if (ret == 0)
        ret = vfs_name_get(newdir, newname, LOOKUP_PERM, &new);
    if (ret == 0)
        ret = rename_names(&old, &new);
    vfs_name_put(&new);
    vfs_name_put(&old);
    return ret;
}

int vfs_rmdir(const struct path *dir, const char *name)
{
    struct vfs_name n;
    int ret = vfs_name_get(dir, name, LOOKUP_PERM | LOOKUP_LOCK, &n);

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

    if (!f->f_dentry || !f->inode || !S_ISDIR(f->inode->i_mode))
        return -ENOTDIR;
    dir_lock_shared(f->inode);
    ret = d_is_dead(f->f_dentry) ? -ENOENT : inode_readdir(f->inode, entries, max);
    dir_unlock_shared(f->inode);
    return ret;
}

int vfs_readdir(const char *path, struct vfs_dirent *entries, int max)
{
    struct inode *dir;
    struct path file;
    int ret;

    if (!path || !entries || max <= 0)
        return -EINVAL;
    if (!ir0_current_cred())
        return -ESRCH;
    ret = kern_path(path, &file);
    if (ret != 0)
        return ret;
    dir = file.dentry->d_inode;
    if (!S_ISDIR(dir->i_mode))
        ret = -ENOTDIR;
    /* Listing a directory reads it; search only lets a path go through. */
    if (ret == 0)
        ret = vfs_permission(&file, ACCESS_READ, ir0_current_cred());
    if (ret == 0)
    {
        dir_lock_shared(dir);
        ret = inode_readdir(dir, entries, max);
        dir_unlock_shared(dir);
    }
    path_put(&file);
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

int vfs_chown(const struct path *file, uid_t owner, gid_t group)
{
    int ret = mnt_want_write(file->mnt);

    if (ret != 0)
        return ret;
    ret = chown_inode(file->dentry->d_inode, owner, group);
    mnt_drop_write(file->mnt);
    if (ret == 0)
        fsnotify_dentry(file->dentry, IN_ATTRIB);
    return ret;
}

int vfs_chmod(const struct path *file, mode_t mode)
{
    int ret = mnt_want_write(file->mnt);

    if (ret != 0)
        return ret;
    ret = chmod_inode(file->dentry->d_inode, mode);
    mnt_drop_write(file->mnt);
    if (ret == 0)
        fsnotify_dentry(file->dentry, IN_ATTRIB);
    return ret;
}

/* What @f is, a link or a device that O_PATH named too. */
static struct inode *file_dinode(const struct vfs_file *f)
{
    return f->inode || !f->f_dentry ? f->inode : f->f_dentry->d_inode;
}

int vfs_fchown(struct vfs_file *f, uid_t owner, gid_t group)
{
    struct inode *inode;
    int ret;

    inode = f ? file_dinode(f) : NULL;
    if (!inode)
        return -EBADF;
    ret = mnt_want_write(f->f_mnt);
    if (ret != 0)
        return ret;
    ret = chown_inode(inode, owner, group);
    mnt_drop_write(f->f_mnt);
    if (ret == 0)
        fsnotify_file(f, IN_ATTRIB);
    return ret;
}

int vfs_fchmod(struct vfs_file *f, mode_t mode)
{
    struct inode *inode;
    int ret;

    inode = f ? file_dinode(f) : NULL;
    if (!inode)
        return -EBADF;
    ret = mnt_want_write(f->f_mnt);
    if (ret != 0)
        return ret;
    ret = chmod_inode(inode, mode);
    mnt_drop_write(f->f_mnt);
    if (ret == 0)
        fsnotify_file(f, IN_ATTRIB);
    return ret;
}

int vfs_truncate_inode(struct inode *inode, size_t length)
{
    process_t *curr = process_get_current();

    /* Linux inode_newsize_ok(): growing past RLIMIT_FSIZE is SIGXFSZ, EFBIG. */
    if (curr && length > curr->rlimits[IR0_RLIMIT_FSIZE].rlim_cur)
    {
        (void)send_signal(curr->task.pid, SIGXFSZ);
        return -EFBIG;
    }
    return inode_text_busy(inode) ? -ETXTBSY : inode_truncate(inode, length);
}

int vfs_truncate(const struct path *file, size_t length)
{
    struct inode *inode = file->dentry->d_inode;
    int ret = S_ISDIR(inode->i_mode) ? -EISDIR : 0;

    if (ret == 0)
        ret = vfs_permission(file, ACCESS_WRITE, ir0_current_cred());
    if (ret == 0)
        ret = mnt_want_write(file->mnt);
    if (ret != 0)
        return ret;
    ret = vfs_truncate_inode(inode, length);
    mnt_drop_write(file->mnt);
    if (ret == 0)
    {
        fsnotify_dentry(file->dentry, IN_MODIFY);
        filemap_unmap_truncated(inode, length);
    }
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

int vfs_utimens(const struct path *file, const struct timespec times[2])
{
    const struct ir0_task_cred *cred = ir0_current_cred();
    struct inode *inode = file->dentry->d_inode;
    struct iattr ia = { 0 };
    stat_t st;
    bool now;
    int ret;

    if (!cred)
        return -ESRCH;
    ret = mnt_want_write(file->mnt);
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
            fsnotify_dentry(file->dentry, IN_ATTRIB);
    }
    mnt_drop_write(file->mnt);
    return ret;
}
