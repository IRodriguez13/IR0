/**
 * IR0 Kernel — Core system software
 * Copyright (C) 2026  Iván Rodriguez
 *
 * This file is part of the IR0 Operating System.
 * Distributed under the terms of the GNU General Public License v3.0.
 * See the LICENSE file in the project root for full license information.
 *
 * File: vfs_mount.c
 * Description: VFS mount table — filesystem registry, mount namespaces,
 *              mount, remount, umount, propagation types, pivot_root,
 *              root mount and statfs.
 */

/* SPDX-License-Identifier: GPL-3.0-only */

#include "vfs.h"
#include <ir0/atomic.h>
#include <ir0/capability.h>
#include <ir0/kmem.h>
#include <ir0/cred.h>
#include <ir0/blockdev.h>
#include <ir0/buffer.h>
#include <ir0/cmdline.h>
#include <ir0/dcache.h>
#include <ir0/filemap.h>
#include <ir0/inode.h>
#include <ir0/libfs.h>
#include <ir0/partition.h>
#include <ir0/klog.h>
#include <ir0/statfs.h>
#include <ir0/process.h>
#include <ir0/mnt_namespace.h>
#include <ir0/nsproxy.h>
#include <ir0/fs_struct.h>
#include <ir0/file.h>
#include <ir0/poll.h>
#include <ir0/user_namespace.h>
#include <ir0/wait.h>
#include <ir0/seqlock.h>
#include <string.h>
#include "vfs_internal.h"

/* No writer, and none may begin: a remount is at it. */
#define MNT_WRITE_HOLD (-1)

/* ------------------------------------------------------------------ */
/*  Global state                                                       */
/* ------------------------------------------------------------------ */
static struct file_system_type *fs_types  = NULL;

/*
 * Who looks a mount up takes this, counts what it found and lets go: no other
 * lock is taken with it. Who changes a table (the list, a path, mnt_parent)
 * takes it for the change, and is the only one: namespace_lock().
 */
/* Odd while mount_lock is held for a change. */
static seqcount_t mount_seq = SEQCNT_ZERO;
static ir0_spinlock_t mount_lock = IR0_SPINLOCK_INIT(IR0_LOCK_SUBSYS_LEAF);

struct mnt_namespace init_mnt_ns = {
    .count = { ATOMIC_INIT(1) },
    .ns = { .inum = PROC_MNT_INIT_INO, .ops = &mntns_operations,
	        .user_ns = &init_user_ns },
    .poll = WAIT_QUEUE_HEAD_INIT,
};
/* Every mount namespace, for the names their filesystems answer to. */
struct mnt_namespace *mnt_ns_list = &init_mnt_ns;
/*
 * Mounts in no table any more, and namespaces nothing holds. vfs_reap()
 * frees them at the end of the VFS operation that let them go, or, for a
 * mount still in use then, of the one that drops its last reference. The
 * namespace_lock() guards the mounts, reap_lock the namespaces; nr_detached is
 * for mntput(), without either.
 */
static struct vfs_mount *detached_mounts;
static atomic_t nr_detached = ATOMIC_INIT(0);
static struct mnt_namespace *dead_mnt_ns;
static ir0_spinlock_t reap_lock = IR0_SPINLOCK_INIT(IR0_LOCK_SUBSYS);
static atomic_t reap_pending = ATOMIC_INIT(0);

/* The depth is the holder's; the boot context, before the first task, has no task. */
static void vfs_reap(void);
static DEFINE_MUTEX(namespace_mutex);
static int namespace_depth;

void namespace_lock(void)
{
    if (!mutex_is_held(&namespace_mutex))
        mutex_lock(&namespace_mutex);
    namespace_depth++;
}

static bool namespace_trylock(void)
{
    if (!mutex_trylock(&namespace_mutex))
        return false;
    namespace_depth = 1;
    return true;
}

void namespace_unlock(void)
{
    if (namespace_depth > 1)
    {
        namespace_depth--;
        return;
    }
    do
    {
        /* Nobody walks the mount tables any more: what was let go can go. */
        vfs_reap();
        namespace_depth = 0;
        mutex_unlock(&namespace_mutex);
        /* Who found it locked meanwhile left the rest to this task. */
        smp_mb();
    } while (atomic_read(&reap_pending) && namespace_trylock());
}

/*
 * Never waits, so the last reference of an inode or a mount can go whatever
 * locks its holder has: with the tables locked, who has them does the work.
 */
void vfs_reap_later(void)
{
    atomic_set(&reap_pending, 1);
    smp_mb();
    if (!mutex_is_held(&namespace_mutex) && namespace_trylock())
        namespace_unlock();
}

struct mnt_namespace *current_mnt_ns(void)
{
    return current_nsproxy()->mnt_ns;
}

static int vfs_path_ends_with(const char *path, const char *tail)
{
    size_t plen = strlen(path);
    size_t tlen = strlen(tail);

    return plen >= tlen && strcmp(path + plen - tlen, tail) == 0;
}

int vfs_mount_table_file(const char *path)
{
    if (!path || strncmp(path, "/proc/", 6) != 0)
        return 0;
    return vfs_path_ends_with(path, "/mountinfo") ||
           vfs_path_ends_with(path, "/mounts") ||
           vfs_path_ends_with(path, "/mountstats");
}

void vfs_mount_file_opened(struct vfs_file *vf)
{
    struct mnt_namespace *ns;

    ns = current_mnt_ns();
    vf->poll_event = ns ? ns->event : 0;
}

unsigned int vfs_mountinfo_poll(struct file *f, struct vfs_file *vf,
                                struct poll_table_struct *pt)
{
    struct mnt_namespace *ns = current_mnt_ns();
    unsigned int mask = POLLIN | POLLRDNORM;

    if (!ns)
        return mask;
    poll_wait(f, &ns->poll, pt);
    if (vf->poll_event != ns->event)
    {
        vf->poll_event = ns->event;
        mask |= POLLERR | POLLPRI;
    }
    return mask;
}

/* Linux touch_mnt_namespace(): wake mountinfo pollers after the table changes. */
static void vfs_mnt_ns_changed(void)
{
    struct mnt_namespace *ns = current_mnt_ns();

    if (!ns)
        return;
    ns->event++;
    wake_up(&ns->poll);
    poll_wake_check();
}

/* The caller's mount table (namespace locked). */
static struct vfs_mount **mount_head(void)
{
    return &current_mnt_ns()->mounts;
}

static int vfs_mnt_under(const struct vfs_mount *m, const struct vfs_mount *top);

/* Newest mount of @ns at @path, @skip aside (the list is newest first). */
static struct vfs_mount *vfs_ns_mount_at(struct mnt_namespace *ns,
					 const char *path, size_t len,
					 const struct vfs_mount *skip)
{
    struct vfs_mount *m;

    for (m = ns->mounts; m; m = m->next)
    {
        if (m == skip)
            continue;
        if (strlen(m->path) == len && memcmp(m->path, path, len) == 0)
            return m;
    }
    return NULL;
}

/*
 * Linux path walk: a mount is reachable only through its parent. An
 * overmount covers the mount under it, so children of the covered mount
 * are not found by a path that now walks the top.
 */
static int vfs_mnt_visible(struct mnt_namespace *ns, const struct vfs_mount *m)
{
    const struct vfs_mount *p = m;
    int hops = 0;

    if (!m)
        return 0;
    /* Only the top of an overmount stack is reachable by path. */
    if (vfs_ns_mount_at(ns, m->path, strlen(m->path), NULL) != m)
        return 0;
    while (p->mnt_parent && strcmp(p->mnt_parent->path, p->path) == 0)
    {
        if (++hops > 64)
            return 0;
        p = p->mnt_parent;
    }
    if (!p->mnt_parent)
        return 1;
    return vfs_mnt_visible(ns, p->mnt_parent);
}

struct vfs_mount *vfs_ns_find_mount(struct mnt_namespace *ns, const char *path,
                                    const struct vfs_mount *skip)
{
    struct vfs_mount *best = NULL;
    size_t best_len = 0;
    size_t plen = strlen(path);

    for (struct vfs_mount *m = ns->mounts; m; m = m->next) {
        size_t mlen = strlen(m->path);
        if (m == skip)
            continue;
        if (mlen > plen)
            continue;
        if (strncmp(path, m->path, mlen) != 0)
            continue;
        if (mlen < plen && m->path[mlen - 1] != '/' && path[mlen] != '/')
            continue;
        if (!vfs_mnt_visible(ns, m))
            continue;
        if (mlen > best_len) {
            best_len = mlen;
            best = m;
        }
    }
    return best;
}

/*
 * Parent of a new mount at @path (Linux where_to_mount()): the mount
 * already there, or the visible mount of the parent directory.
 */
static struct vfs_mount *vfs_parent_for_new(struct mnt_namespace *ns,
					    const char *path,
					    const struct vfs_mount *self)
{
    struct vfs_mount *covered;
    struct vfs_mount *dir_mnt;
    char dir[VFS_PATH_MAX];
    char *slash;
    size_t n;

    covered = vfs_ns_mount_at(ns, path, strlen(path), self);
    if (strcmp(path, "/") == 0)
        return covered;
    n = strlen(path);
    if (n >= sizeof(dir))
        return NULL;
    memcpy(dir, path, n + 1);
    slash = strrchr(dir, '/');
    if (!slash)
        return NULL;
    if (slash == dir)
        dir[1] = '\0';
    else
        *slash = '\0';
    /*
     * A recursive bind of a staging root onto itself covers the first
     * bind. Mounts copied with the first bind stay in the table at the
     * same paths, but they are not on the tree the destination now
     * shows. Stacking a new copy (or a moved proc) on that leftover
     * hides /proc: systemd-logind then fails with 226/NAMESPACE.
     */
    dir_mnt = vfs_ns_find_mount(ns, dir, self);
    if (covered && dir_mnt &&
        (covered == dir_mnt || vfs_mnt_under(covered, dir_mnt)))
        return covered;
    if (covered && !dir_mnt)
        return covered;
    return dir_mnt;
}

void vfs_ns_reparent(struct mnt_namespace *ns, struct vfs_mount *m)
{
    if (m)
        m->mnt_parent = vfs_parent_for_new(ns, m->path, m);
}

/* @m is @top or sits on it through mnt_parent (Linux next_mnt()). */
static int vfs_mnt_under(const struct vfs_mount *m, const struct vfs_mount *top)
{
    int hops = 0;

    for (; m; m = m->mnt_parent)
    {
        if (m == top)
            return 1;
        if (++hops > 64)
            return 0;
    }
    return 0;
}

/* The mount of the caller's table that holds @path, not counted. */
static struct vfs_mount *find_mount(const char *path)
{
    return vfs_ns_find_mount(current_mnt_ns(), path, NULL);
}

/* The one a path walk meets at exactly @path, not counted, or NULL. */
static struct vfs_mount *mount_at(const char *path)
{
    struct mnt_namespace *ns = current_mnt_ns();
    struct vfs_mount *m = vfs_ns_mount_at(ns, path, strlen(path), NULL);

    /* A covered mount is still in the table, not on the path. */
    return vfs_mnt_visible(ns, m) ? m : NULL;
}

/* The bit of @path in mnt_namespace.filter. */
static unsigned int mount_filter_bit(const char *path)
{
    uint32_t hash = 2166136261u; /* FNV-1a */

    for (; *path; path++)
        hash = (hash ^ (uint8_t)*path) * 16777619u;
    return (hash ^ (hash >> 16)) % MNT_FILTER_BITS;
}

unsigned long mount_write_lock(void)
{
    unsigned long flags = ir0_spin_lock_irqsave(&mount_lock);

    write_seqcount_begin(&mount_seq);
    /* A walk counts a mount, then looks at mount_seq: one of us sees it. */
    smp_mb();
    return flags;
}

void mount_write_unlock(struct mnt_namespace *ns, unsigned long flags)
{
    uint64_t bits[MNT_FILTER_WORDS] = { 0 };
    const struct vfs_mount *m;
    unsigned int i;

    for (m = ns->mounts; m; m = m->next)
    {
        i = mount_filter_bit(m->path);
        bits[i / 64] |= 1ULL << (i % 64);
    }
    for (i = 0; i < MNT_FILTER_WORDS; i++)
        atomic64_set(&ns->filter[i], (int64_t)bits[i]);
    write_seqcount_end(&mount_seq);
    ir0_spin_unlock_irqrestore(&mount_lock, flags);
}

/* 0 for most names of a walk, which are no mount point. */
static int mount_filter_test(const char *path)
{
    const struct mnt_namespace *ns = current_mnt_ns();
    unsigned int bit = mount_filter_bit(path);

    return (uint64_t)atomic64_read(&ns->filter[bit / 64]) >> (bit % 64) & 1;
}

unsigned int mount_seq_begin(void)
{
    return read_seqcount_begin(&mount_seq);
}

int mount_seq_retry(unsigned int seq)
{
    return read_seqcount_retry(&mount_seq, seq);
}

struct vfs_mount *lookup_mnt_rcu(const char *path)
{
    return mount_filter_test(path) ? mount_at(path) : NULL;
}

struct vfs_mount *lookup_mnt(const char *path)
{
    struct vfs_mount *m;
    unsigned long flags;

    if (!mount_filter_test(path))
        return NULL;
    flags = ir0_spin_lock_irqsave(&mount_lock);
    m = mntget(mount_at(path));
    ir0_spin_unlock_irqrestore(&mount_lock, flags);
    return m;
}

struct vfs_mount *vfs_find_mount(const char *path)
{
    unsigned long flags = ir0_spin_lock_irqsave(&mount_lock);
    struct vfs_mount *m = mntget(find_mount(path));

    ir0_spin_unlock_irqrestore(&mount_lock, flags);
    return m;
}

struct vfs_mount *mntget(struct vfs_mount *m)
{
    if (m)
        refcount_inc(&m->mnt_count);
    return m;
}

void mntput(struct vfs_mount *m)
{
    if (!m || !refcount_dec_and_test(&m->mnt_count))
        return;
    /* @m may be gone now. The full barrier pairs with vfs_mount_drop()'s. */
    if (atomic_read(&nr_detached) == 0)
        return;
    vfs_reap_later();
}

/*
 * The directory a new mount @m shows: a root dentry for the inode of its
 * backend root, or NULL when the filesystem has no lookup (the walk then
 * fails on it with ENODEV).
 */
static struct dentry *vfs_mount_root_dentry(struct vfs_mount *m)
{
    struct inode *inode = iget_root(m->sb);
    struct dentry *root = d_alloc_root(inode);

    if (!root)
        iput(inode);
    return root;
}

int mnt_path_prepend(const struct vfs_mount *m, char *buf, size_t pos)
{
    const char next = buf[pos];
    unsigned int seq;
    size_t len;
    int ret;

    do
    {
        seq = read_seqcount_begin(&mount_seq);
        len = strlen(m->path);
        /* "/" followed by names is already their leading slash. */
        if (len == 1 && next == '/')
            len = 0;
        ret = pos >= len ? (int)(pos - len) : -ENAMETOOLONG;
        if (ret >= 0)
            memcpy(buf + ret, m->path, len);
    } while (read_seqcount_retry(&mount_seq, seq));
    return ret;
}

int vfs_path_mount_id(const char *path, int *at_root)
{
    struct vfs_mount *m = vfs_find_mount(path);
    int id = m ? m->mnt_id : 0;

    *at_root = m && strcmp(m->path, path) == 0;
    mntput(m);
    return id;
}

int vfs_mnt_is_readonly(const struct vfs_mount *m)
{
    return (m->flags & IR0_MS_RDONLY) || (m->sb && (m->sb->s_flags & SB_RDONLY));
}

/* One more writer in @writers, unless a remount holds them off. */
static int writers_get(atomic_t *writers)
{
    int n = atomic_read(writers);

    while (n != MNT_WRITE_HOLD)
    {
        int seen = atomic_cmpxchg(writers, n, n + 1);

        if (seen == n)
            return 0;
        n = seen;
    }
    return -EROFS;
}

/* Nobody writes, and nobody begins to until atomic_set(@writers, 0). */
static int writers_hold(atomic_t *writers)
{
    return atomic_cmpxchg(writers, 0, MNT_WRITE_HOLD) == 0 ? 0 : -EBUSY;
}

int mnt_want_write(struct vfs_mount *m)
{
    int ret = writers_get(&m->mnt_writers);

    if (ret != 0)
        return ret;
    ret = m->sb ? writers_get(&m->sb->s_writers) : 0;
    if (ret != 0)
    {
        (void)atomic_add_return(-1, &m->mnt_writers);
        return ret;
    }
    mntget(m);
    /* The flags change only while a remount holds writers off. */
    if (vfs_mnt_is_readonly(m))
    {
        mnt_drop_write(m);
        return -EROFS;
    }
    return 0;
}

void mnt_drop_write(struct vfs_mount *m)
{
    if (!m)
        return;
    if (m->sb)
        (void)atomic_add_return(-1, &m->sb->s_writers);
    (void)atomic_add_return(-1, &m->mnt_writers);
    mntput(m);
}

/*
 * Set-user-ID / set-group-ID on exec is allowed only on mounts that are not
 * MS_NOSUID and expose a real on-disk backend. Pseudo / nodev
 * filesystems default to nosuid at mount time — not by comparing fs name.
 */
int vfs_path_allows_setid(const char *path)
{
    struct vfs_mount *m;
    int ret;

    if (!path)
        return 0;

    m = vfs_find_mount(path);
    ret = m && m->fs && m->fs->s_op && !(m->flags & IR0_MS_NOSUID);
    mntput(m);
    return ret;
}

/*
 * The number the files of a new mount have for st_dev: that of its disk, or
 * one of its own (Linux get_anon_bdev()).
 */
static void vfs_set_sb_dev(struct super_block *sb,
                           const struct file_system_type *ft, const char *dev)
{
    static unsigned int next_anon; /* namespace_lock() */
    struct vfs_bdev bdev;
    unsigned int minor;

    if ((ft->fs_flags & FS_REQUIRES_DEV) && lookup_bdev(dev, &bdev) == 0 &&
        bdev.rdev != 0)
    {
        sb->s_dev = bdev.rdev;
        sb->s_bdev = bdev.dev;
        return;
    }
    minor = 1 + next_anon++ % 255;
    sb->s_dev = IR0_MKDEV(0, minor);
}

static int vfs_new_mount_id(void)
{
    static int last_id = 1; /* namespace_lock() */

    return ++last_id;
}

static unsigned long vfs_default_mount_flags(const struct file_system_type *ft)
{
    return (ft->fs_flags & FS_NOSUID_DEFAULT) ? IR0_MS_NOSUID : 0;
}

static void normalize_mount_path(const char *in, char *out, size_t out_sz)
{
    if (!in || !out || out_sz == 0)
        return;

    strncpy(out, in, out_sz - 1);
    out[out_sz - 1] = '\0';

    size_t len = strlen(out);
    while (len > 1 && out[len - 1] == '/')
    {
        out[len - 1] = '\0';
        len--;
    }
}

/* ------------------------------------------------------------------ */
/*  Lifecycle                                                          */
/* ------------------------------------------------------------------ */

/* Linux register_filesystem(): append @fs, keeping registration order. */
static int vfs_register_fs(struct file_system_type *fs)
{
    struct file_system_type **link = &fs_types;

    if (!fs || !fs->name || strlen(fs->name) == 0)
        return -EINVAL;

    for (; *link; link = &(*link)->next)
        if (strcmp((*link)->name, fs->name) == 0)
            return -EEXIST;

    fs->next = NULL;
    *link = fs;
    return 0;
}

static int vfs_init(void)
{
    fs_types = NULL;
    init_mnt_ns.mounts = NULL;
    for (size_t i = 0; vfs_builtin_filesystems[i]; i++)
        (void)vfs_register_fs(vfs_builtin_filesystems[i]);
    if (DEBUG_VFS)
    {
        klog_info("VFS", "CLASSIFY VFS_FS_CONTRACT_ACTIVE");
        klog_info("VFS", "CLASSIFY VFS_FS_CONTRACT_DOCUMENTED");
        klog_info("VFS", "CLASSIFY SYSCALLS_USE_VFS_ONLY");
        klog_info("VFS", "CLASSIFY FUTURE_FS_READY");
    }
    return 0;
}

const struct file_system_type *vfs_get_fstypes(void)
{
    return fs_types;
}

struct vfs_mount *vfs_get_mounts(void)
{
    return *mount_head();
}

int vfs_sync(void)
{
    /* What shared mappings stored, then the devices. */
    filemap_writeback_all();
    sync_bdevs();
    return 0;
}

int lookup_bdev(const char *source, struct vfs_bdev *bdev)
{
    const char *name;
    stat_t st;
    int ret;

    if (!source || !source[0] || !bdev)
        return -EINVAL;

    memset(bdev, 0, sizeof(*bdev));
    name = strncmp(source, "/dev/", 5) == 0 ? source + 5 : source;
    bdev->dev = ir0_block_lookup_by_name(name);
    if (bdev->dev) {
        bdev->rdev = ir0_block_devt(bdev->dev);
        return 0;
    }

    /* Not a block device: tell a missing path from a file of another type. */
    {
        char *path __free(kfree) = kmalloc(VFS_PATH_MAX);
        if (!path)
            return -ENOMEM;

        strncpy(path, source, VFS_PATH_MAX - 1);
        path[VFS_PATH_MAX - 1] = '\0';
        ret = vfs_follow_symlinks(path, VFS_PATH_MAX);
        if (ret == 0)
            ret = vfs_stat(path, &st);
    }
    if (ret != 0)
        return ret;
    return S_ISBLK(st.st_mode) ? -ENXIO : -ENOTBLK;
}

static struct file_system_type *vfs_find_fstype(const char *name)
{
    for (struct file_system_type *t = fs_types; t; t = t->next) {
        if (strcmp(t->name, name) == 0 ||
            (t->alias && strcmp(t->alias, name) == 0))
            return t;
    }
    return NULL;
}

static int vfs_mount_locked(const char *dev, const char *path,
                            const char *fstype, const char *data);

static int vfs_bind_mount_locked(const char *source, const char *target);

/*
 * Mount @ft, a view of another mount's directory, at @path: a bind of that
 * directory that names @ft as its type.
 */
static int vfs_view_mount_locked(struct file_system_type *ft, const char *path)
{
    int ret = vfs_bind_mount_locked(ft->view_of, path);

    if (ret == 0)
        (*mount_head())->fs = ft;
    return ret;
}

/* @m leaves the caller's table (namespace locked). */
static void vfs_unhash_mount(const struct vfs_mount *m)
{
    struct vfs_mount **link = mount_head();
    unsigned long flags = mount_write_lock();

    while (*link && *link != m)
        link = &(*link)->next;
    if (*link)
        *link = m->next;
    mount_write_unlock(current_mnt_ns(), flags);
}

/* The same if nobody holds @m, which a walk may have found meanwhile. */
static int vfs_unhash_idle(struct vfs_mount *m)
{
    struct mnt_namespace *ns = current_mnt_ns();
    struct vfs_mount **link;
    unsigned long flags = mount_write_lock();
    int idle = refcount_read(&m->mnt_count) == 0;

    for (link = &ns->mounts; idle && *link; link = &(*link)->next)
    {
        if (*link != m)
            continue;
        *link = m->next;
        break;
    }
    mount_write_unlock(ns, flags);
    return idle;
}

/* @m, whose path is set, joins the caller's table. */
static void vfs_hash_mount(struct vfs_mount *m)
{
    struct mnt_namespace *ns = current_mnt_ns();
    unsigned long flags = mount_write_lock();

    m->next = ns->mounts;
    ns->mounts = m;
    m->mnt_parent = vfs_parent_for_new(ns, m->path, m);
    mount_write_unlock(ns, flags);
}

/* The same, and it goes. */
static void vfs_mount_unlink(struct vfs_mount *m)
{
    vfs_unhash_mount(m);
    vfs_mount_drop(m);
}

/*
 * @tree, @n mounts just put in the caller's table (the first one on a
 * directory of another mount, the rest below it), go to the peers and
 * slaves of that mount; on an error they are taken away again.
 */
static int vfs_mount_propagate(struct vfs_mount *const *tree, size_t n)
{
    struct vfs_mount *dest = vfs_ns_find_mount(current_mnt_ns(),
                                               tree[0]->path, tree[0]);
    int ret = propagate_mnt(dest, tree, n);

    while (ret != 0 && n > 0)
        vfs_mount_unlink(tree[--n]);
    return ret;
}

int vfs_mount(const char *dev, const char *path, const char *fstype,
              const char *data)
{
    struct vfs_mount *head;
    int ret;
    int changed;

    namespace_lock();
    head = *mount_head();
    ret = vfs_mount_locked(dev, path, fstype, data);
    /* A single-instance type mounted there already adds nothing. */
    if (ret == 0 && *mount_head() != head)
    {
        struct vfs_mount *m = *mount_head();

        ret = vfs_mount_propagate(&m, 1);
    }
    changed = ret == 0 && *mount_head() != head;
    namespace_unlock();
    if (changed)
        vfs_mnt_ns_changed();
    return ret;
}

/* Drop @m's hold on its filesystem and free it (namespace locked). */
static void vfs_mount_free(struct vfs_mount *m)
{
    dput(m->mnt_root);
    if (m->sb && --m->sb->s_count == 0)
    {
        if (m->fs && m->fs->kill_sb)
            m->fs->kill_sb(m->sb);
        put_user_ns(m->sb->s_user_ns);
        kfree_rcu(m->sb, s_rcu);
    }
    kfree_rcu(m, mnt_rcu);
}

/*
 * The filesystem of @m, its last mount, can go: its cached names are
 * dropped, and no file of it but those of the mount itself may still be
 * held.
 */
static int vfs_sb_idle(struct vfs_mount *m)
{
    int own;

    if (!m->sb || m->sb->s_count != 1)
        return 1;
    d_prune_sb(m->sb);
    /* What the mount shows, and for a bind the directories above it. */
    own = d_depth(m->mnt_root);
    if (sb_inodes(m->sb) > own)
        return 0;
    /* The bind of a file that is open has no other inode either. */
    return !m->mnt_root || S_ISDIR(m->mnt_root->d_inode->i_mode) ||
           inode_users(m->mnt_root->d_inode) <= 1;
}

/*
 * Let go of @m, in no table any more: it goes when nothing holds it, at the
 * end of this operation at the earliest. namespace locked.
 */
void vfs_mount_drop(struct vfs_mount *m)
{
    m->next = detached_mounts;
    if (m->sb)
        m->sb->s_detached = 1;
    detached_mounts = m;
    /*
     * Fully ordered: a mntput() that still reads 0 dropped its reference
     * before vfs_reap() looks at the count.
     */
    (void)atomic_add_return(1, &nr_detached);
    vfs_reap_later();
}

/* Take a detached mount nothing holds any more off the list, or NULL. */
static struct vfs_mount *vfs_detached_idle(void)
{
    struct vfs_mount **link;
    struct vfs_mount *m;

    for (link = &detached_mounts; (m = *link) != NULL; link = &m->next)
    {
        if (refcount_read(&m->mnt_count) > 0 || !vfs_sb_idle(m))
            continue;
        *link = m->next;
        (void)atomic_add_return(-1, &nr_detached);
        return m;
    }
    return NULL;
}

/* Take @ns, which nothing holds, off the list of namespaces and free it. */
static void vfs_mnt_ns_free(struct mnt_namespace *ns)
{
    struct mnt_namespace **link;
    struct vfs_mount *m;

    for (link = &mnt_ns_list; *link; link = &(*link)->next_ns)
    {
        if (*link == ns)
        {
            *link = ns->next_ns;
            break;
        }
    }
    /* Children first: the table is newest first, and a mount is above. */
    while ((m = ns->mounts) != NULL)
    {
        ns->mounts = m->next;
        vfs_mount_drop(m);
    }
    /* Waiters queued on this table must not keep a pointer into freed memory. */
    wake_up_pollfree(&ns->poll);
    kfree(ns);
}

/* A namespace nothing holds, off the list, or NULL. */
static struct mnt_namespace *dead_mnt_ns_pop(void)
{
    unsigned long flags = ir0_spin_lock_irqsave(&reap_lock);
    struct mnt_namespace *ns = dead_mnt_ns;

    if (ns)
        dead_mnt_ns = ns->next_dead;
    ir0_spin_unlock_irqrestore(&reap_lock, flags);
    return ns;
}

static void vfs_reap(void)
{
    struct mnt_namespace *ns;
    struct vfs_mount *m;

    while (atomic_cmpxchg(&reap_pending, 1, 0) == 1)
    {
        while ((ns = dead_mnt_ns_pop()) != NULL)
            vfs_mnt_ns_free(ns);
        /* Freeing one may drop others: the list is walked anew each time. */
        while ((m = vfs_detached_idle()) != NULL)
        {
            vfs_mount_free(m);
        }
    }
}

static int vfs_mount_locked(const char *dev, const char *path,
                            const char *fstype, const char *data)
{
    char *mount_path __free(kfree) = kmalloc(VFS_PATH_MAX);
    if (!mount_path)
        return -ENOMEM;

    const struct fs_context fc = { .source = dev, .options = data };

    if (!fstype || !path)
        return -EINVAL;
    if (!may_mount())
        return -EPERM;

    int ret = vfs_validate_path(path);
    if (ret != 0)
        return ret;

    normalize_mount_path(path, mount_path, VFS_PATH_MAX);

    /* Linux do_new_mount(): an unknown type is -ENODEV before anything else. */
    struct file_system_type *ft = vfs_find_fstype(fstype);
    if (!ft)
        return -ENODEV;
    if (!ns_capable(mount_user_ns(ft), CAP_SYS_ADMIN))
        return -EPERM;
    if (ft->view_of)
        return vfs_view_mount_locked(ft, mount_path);

    for (struct vfs_mount *existing = *mount_head(); existing;
         existing = existing->next)
    {
        if (strcmp(existing->path, mount_path) != 0)
            continue;
        /*
         * Linux do_new_mount() stacks a new mount on an occupied
         * mountpoint. systemd's sd-mkdcreds mounts a private tmpfs
         * (or ramfs) on /dev/shm; EBUSY there made every service
         * that sets up credentials fail with EPROTO.
         * A single-instance type mounted where it is changes nothing.
         */
        if (existing->fs == ft && (ft->fs_flags & FS_SINGLE_INSTANCE) &&
            (!ft->test_super || ft->test_super(existing->sb)))
            return 0;
        break;
    }

    struct vfs_mount *m = kcalloc(1, sizeof(*m));
    if (!m)
        return -ENOMEM;
    m->sb = kcalloc(1, sizeof(*m->sb));
    if (!m->sb)
    {
        kfree(m);
        return -ENOMEM;
    }
    m->sb->s_op = ft->s_op;
    m->sb->i_op = ft->i_op;
    m->sb->io_op = ft->io_op;
    m->sb->s_flags = (ft->fs_flags & FS_NO_DCACHE) ? SB_NOCACHE : 0;
    m->sb->s_count = 1;
    mutex_init(&m->sb->s_vfs_rename_mutex);
    mutex_init(&m->sb->s_ops_lock);
    atomic_set(&m->sb->s_writers, 0);
    m->sb->s_user_ns = get_user_ns(mount_user_ns(ft));
    vfs_set_sb_dev(m->sb, ft, dev);
    m->mnt_id = vfs_new_mount_id();
    m->mnt_root = NULL;
    refcount_set(&m->mnt_count, 0);
    atomic_set(&m->mnt_writers, 0);

    strncpy(m->path, mount_path, sizeof(m->path) - 1);
    m->path[sizeof(m->path) - 1] = '\0';
    if (dev) {
        strncpy(m->dev, dev, sizeof(m->dev) - 1);
        m->dev[sizeof(m->dev) - 1] = '\0';
    } else {
        m->dev[0] = '\0';
    }
    m->fs = ft;
    m->flags = vfs_default_mount_flags(ft);

    strcpy(m->root_path, "/");
    ret = mount_too_revealing(ft, m);
    if (ret == 0)
        ret = ft->fill_super(m->sb, &fc);
    if (ret == 0)
    {
        m->mnt_root = vfs_mount_root_dentry(m);
        if (!m->mnt_root)
            ret = -ENOMEM;
    }
    if (ret != 0)
    {
        vfs_mount_free(m);
        return ret;
    }

    vfs_hash_mount(m);
    return 0;
}

static int vfs_bind_mount_locked(const char *source, const char *target);

/* @path is @top or below it. */
static int vfs_path_at_or_below(const char *path, const char *top)
{
    size_t n = strlen(top);

    if (strcmp(top, "/") == 0)
        return 1;
    return strncmp(path, top, n) == 0 && (path[n] == '\0' || path[n] == '/');
}

/*
 * The mounts of the caller's table strictly below @source_path, but an
 * unbindable one and what is below it (Linux copy_tree() without
 * CL_COPY_UNBINDABLE), outermost first into @out (room for @cap): their
 * count. With @out NULL only counted.
 */
static size_t vfs_bind_submounts(const char *source_path,
                                 const struct vfs_mount *skip,
                                 struct vfs_mount **out, size_t cap)
{
    size_t count = 0;
    size_t i;

    for (struct vfs_mount *m = *mount_head(); m; m = m->next)
    {
        int hidden = 0;

        if (m == skip || strcmp(m->path, source_path) == 0 ||
            !vfs_path_at_or_below(m->path, source_path))
            continue;
        for (struct vfs_mount *u = *mount_head(); u; u = u->next)
            if (u->mnt_unbindable && u != skip &&
                strcmp(u->path, source_path) != 0 &&
                vfs_path_at_or_below(u->path, source_path) &&
                vfs_path_at_or_below(m->path, u->path))
                hidden = 1;
        if (hidden)
            continue;
        if (out && count < cap)
        {
            /* Outermost first: by the length of their path. */
            for (i = count; i > 0 && strlen(out[i - 1]->path) >
                                         strlen(m->path); i--)
                out[i] = out[i - 1];
            out[i] = m;
        }
        count++;
    }
    return count;
}

/*
 * A bind of @path without the locked mounts below it would show what they
 * cover (Linux has_locked_children()): -EINVAL, and with MS_REC, which only
 * leaves out the unbindable ones, -EPERM (copy_tree()).
 */
static int vfs_bind_locked_below(const char *path, unsigned long flags)
{
    const struct vfs_mount *m;

    for (m = *mount_head(); m; m = m->next)
    {
        if (!(m->mnt_locked & MNT_LOCKED) || strcmp(m->path, path) == 0 ||
            !vfs_path_at_or_below(m->path, path))
            continue;
        if (!(flags & IR0_MS_REC))
            return -EINVAL;
        if (m->mnt_unbindable)
            return -EPERM;
    }
    return 0;
}

/*
 * MS_REC: copies of the mounts below @source_path at the same places below
 * @b's path, in @tree after @b (room for @cap), in the caller's table.
 * Returns how many, or -errno with none of them made.
 */
static int vfs_bind_copy_below(const char *source_path, struct vfs_mount *b,
                               struct vfs_mount **tree, size_t cap)
{
    size_t n = vfs_bind_submounts(source_path, b, tree + 1, cap - 1);
    size_t srclen = strcmp(source_path, "/") == 0 ? 0 : strlen(source_path);
    unsigned long flags;
    size_t i;

    int ret = 0;

    for (i = 0; i < n && ret == 0; i++)
    {
        struct vfs_mount *c = vfs_mount_copy(tree[1 + i]);
        int len;

        if (!c)
        {
            ret = -ENOMEM;
            break;
        }
        len = snprintf(c->path, sizeof(c->path), "%s%s",
                       strcmp(b->path, "/") == 0 ? "" : b->path,
                       tree[1 + i]->path + srclen);
        if (len < 0 || (size_t)len >= sizeof(c->path))
        {
            vfs_mount_drop(c);
            ret = -ENAMETOOLONG;
            break;
        }
        tree[1 + i] = c;
    }
    if (ret != 0)
    {
        /* Those copied so far are not in the table yet. */
        while (i > 0)
            vfs_mount_drop(tree[i--]);
        return ret;
    }
    flags = mount_write_lock();
    for (i = 0; i < n; i++)
    {
        tree[1 + i]->next = *mount_head();
        *mount_head() = tree[1 + i];
    }
    for (i = 0; i < n; i++)
        tree[1 + i]->mnt_parent = vfs_parent_for_new(current_mnt_ns(),
                                                     tree[1 + i]->path,
                                                     tree[1 + i]);
    mount_write_unlock(current_mnt_ns(), flags);
    return (int)n;
}

int vfs_bind_mount(const char *source, const char *target, unsigned long flags)
{
    namespace_t ns_held __free(namespace) = namespace_begin();
    struct vfs_mount **tree __free(kfree) = NULL;
    char *src_path __free(kfree) = kmalloc(VFS_PATH_MAX);
    struct vfs_mount *src;
    struct vfs_mount *b;
    size_t cap = 1;
    int ret;

    if (!src_path)
        return -ENOMEM;
    if (!source)
        return -EINVAL;
    src = find_mount(source);
    normalize_mount_path(source, src_path, VFS_PATH_MAX);
    ret = vfs_bind_locked_below(src_path, flags);
    if (ret != 0)
        return ret;
    if ((flags & IR0_MS_REC) && src)
        cap += vfs_bind_submounts(src_path, NULL, NULL, 0);
    tree = kmalloc(cap * sizeof(*tree));
    if (!tree)
        return -ENOMEM;
    ret = vfs_bind_mount_locked(source, target);
    if (ret != 0)
        return ret;
    b = *mount_head();
    /* Linux clone_mnt(): a peer of a shared source, a slave of its master. */
    b->mnt_group_id = src->mnt_group_id;
    b->mnt_master = src->mnt_master;
    b->mnt_locked = src->mnt_locked & ~MNT_LOCKED;
    tree[0] = b;
    if (cap > 1)
    {
        ret = vfs_bind_copy_below(src_path, b, tree, cap);
        if (ret < 0)
        {
            vfs_mount_unlink(b);
            return ret;
        }
        cap = 1 + (size_t)ret;
    }
    ret = vfs_mount_propagate(tree, cap);
    if (ret == 0)
        vfs_mnt_ns_changed();
    return ret;
}

/* @m shows a mount namespace (Linux is_mnt_ns_file()). */
int vfs_mount_is_mnt_ns(const struct vfs_mount *m)
{
    struct ns_common *ns = m->mnt_root ? ns_of_inode(m->mnt_root->d_inode)
                                       : NULL;

    return ns && ns->ops == &mntns_operations;
}

/* Linux mnt_ns_loop(): numbers only grow, and no older one is mounted. */
static int vfs_mnt_ns_loop(const struct inode *inode)
{
    const struct ns_common *ns = ns_of_inode(inode);

    return ns && ns->ops == &mntns_operations &&
           ns->inum <= current_mnt_ns()->ns.inum;
}

/* A bind mount for @target, in no table and of nothing yet, into @out. */
static int vfs_bind_alloc(const char *target, struct vfs_mount **out)
{
    struct vfs_mount *b;
    int ret = vfs_validate_path(target);

    if (ret != 0)
        return ret;
    b = kcalloc(1, sizeof(*b));
    if (!b)
        return -ENOMEM;
    normalize_mount_path(target, b->path, sizeof(b->path));
    /*
     * Linux do_loopback() stacks a bind on an occupied mountpoint.
     * systemd-logind bind-mounts the staging root onto itself.
     */
    b->mnt_id = vfs_new_mount_id();
    refcount_set(&b->mnt_count, 0);
    atomic_set(&b->mnt_writers, 0);
    *out = b;
    return 0;
}

/* @b shows the tree of @fs at @root, whose reference it takes over. */
static void vfs_bind_link(struct vfs_mount *b, struct file_system_type *fs,
                          struct super_block *sb, struct dentry *root,
                          unsigned long flags)
{
    b->fs = fs;
    b->sb = sb;
    if (sb)
        sb->s_count++;
    b->mnt_root = root;
    b->flags = flags | IR0_MS_BIND;
    vfs_hash_mount(b);
}

static int vfs_bind_mount_locked(const char *source, const char *target)
{
    struct nameidata nd;
    struct vfs_mount *src;
    struct vfs_mount *b;
    int ret;

    if (!source || !target)
        return -EINVAL;
    ret = vfs_validate_path(source);
    if (ret == 0)
        ret = vfs_bind_alloc(target, &b);
    if (ret != 0)
        return ret;

    src = find_mount(source);
    /* Linux do_loopback(): an unbindable mount is not bound. */
    if (!src || !src->fs || !src->fs->s_op || src->mnt_unbindable)
        ret = -EINVAL;
    if (ret == 0)
        ret = vfs_path_in_fs(source, b->root_path, sizeof(b->root_path));
    if (ret != 0)
    {
        kfree(b);
        return ret;
    }
    /* The bind shows the source's dentry: one tree per sb. */
    ret = vfs_path_walk(source, LOOKUP_FOLLOW, &nd);
    if (ret == 0 && vfs_mnt_ns_loop(nd.dentry->d_inode))
        ret = -EINVAL;
    if (ret == 0)
    {
        memcpy(b->dev, src->dev, sizeof(b->dev));
        vfs_bind_link(b, src->fs, src->sb, dget(nd.dentry), src->flags);
    }
    else
    {
        kfree(b);
    }
    vfs_path_release(&nd);
    return ret;
}

int vfs_bind_inode(struct file_system_type *fs, struct inode *inode,
                   const char *name, const char *target)
{
    namespace_t ns_held __free(namespace) = namespace_begin();
    struct vfs_mount *b;
    struct dentry *root;
    int ret;

    if (vfs_mnt_ns_loop(inode))
        return -EINVAL;
    ret = vfs_bind_alloc(target, &b);
    if (ret != 0)
        return ret;
    ihold(inode);
    root = d_alloc_root(inode);
    if (!root)
    {
        iput(inode);
        kfree(b);
        return -ENOMEM;
    }
    strncpy(b->root_path, name, sizeof(b->root_path) - 1);
    strncpy(b->dev, fs->name, sizeof(b->dev) - 1);
    vfs_bind_link(b, fs, inode->i_sb, root, 0);
    ret = vfs_mount_propagate(&b, 1);
    if (ret == 0)
        vfs_mnt_ns_changed();
    return ret;
}

/*
 * Linux reconfigure_super(): @m's whole filesystem turns read-only or
 * writable. Read-only waits for nobody: -EBUSY while a file of it is open
 * for writing or lives on without a name. What is dirty goes to the disk
 * first, the superblock last.
 */
static int remount_super(struct vfs_mount *m, int rdonly)
{
    struct super_block *sb = m->sb;
    int ret = 0;

    if (!sb || rdonly == !!(sb->s_flags & SB_RDONLY))
        return 0;
    if (rdonly)
    {
        filemap_writeback_all();
        if (inode_sb_busy(sb))
            return -EBUSY;
    }
    if (sb->s_op->remount)
    {
        sb_ops_begin(sb);
        ret = sb->s_op->remount(sb, rdonly);
        sb_ops_end(sb);
    }
    if (ret != 0)
        return ret;
    if (rdonly)
        sb->s_flags |= SB_RDONLY;
    else
        sb->s_flags &= ~SB_RDONLY;
    return 0;
}

int vfs_remount(const char *path, unsigned long flags)
{
    namespace_t ns_held __free(namespace) = namespace_begin();
    char *mount_path __free(kfree) = kmalloc(VFS_PATH_MAX);
    if (!mount_path)
        return -ENOMEM;
    struct vfs_mount *m;
    unsigned long new_flags;
    atomic_t *hold = NULL;
    int ret;

    if (!path)
        return -EINVAL;
    if (!may_mount())
        return -EPERM;

    ret = vfs_validate_path(path);
    if (ret != 0)
        return ret;

    normalize_mount_path(path, mount_path, VFS_PATH_MAX);
    m = find_mount(mount_path);
    if (!m)
        return -EINVAL;

    new_flags = (m->flags & ~(unsigned long)(IR0_MS_RDONLY | IR0_MS_NOSUID)) |
                (flags & (IR0_MS_RDONLY | IR0_MS_NOSUID)) |
                vfs_default_mount_flags(m->fs);
    if (!can_change_locked_flags(m, new_flags))
        return -EPERM;
    if (!(flags & IR0_MS_BIND) && !sb_admin(m->sb))
        return -EPERM;
    /* What is read-only already has no writers to wait for. */
    if ((flags & IR0_MS_RDONLY) && !vfs_mnt_is_readonly(m))
    {
        hold = (flags & IR0_MS_BIND) || !m->sb ? &m->mnt_writers
                                               : &m->sb->s_writers;
        ret = writers_hold(hold);
        if (ret != 0)
            return ret;
    }
    /* With MS_BIND only this mount changes, not its filesystem (Linux). */
    ret = (flags & IR0_MS_BIND) ? 0
                                : remount_super(m, !!(flags & IR0_MS_RDONLY));
    /* The bits IR0 acts on; what the type starts with stays. */
    if (ret == 0)
        m->flags = new_flags;
    if (hold)
        atomic_set_release(hold, 0);
    if (ret != 0)
        return ret;
    vfs_mnt_ns_changed();
    /* As umount(2): the disk is complete when mount(2) returns. */
    if (flags & IR0_MS_RDONLY)
        sync_bdevs();
    return 0;
}

int vfs_is_mountpoint(const char *path)
{
    unsigned long flags = ir0_spin_lock_irqsave(&mount_lock);
    int ret = mount_at(path) != NULL;

    ir0_spin_unlock_irqrestore(&mount_lock, flags);
    return ret;
}

static int vfs_umount_locked(const char *path, int flags);

int vfs_umount(const char *path, int flags)
{
    int ret;

    /* A file that waits to be written keeps its file system busy. */
    filemap_writeback_all();
    namespace_lock();
    ret = vfs_umount_locked(path, flags);
    namespace_unlock();
    if (ret == 0)
        vfs_mnt_ns_changed();
    /* Linux: the disk is complete when umount(2) returns. */
    if (ret == 0)
        sync_bdevs();
    return ret;
}

static int vfs_path_below(const char *path, const char *parent)
{
    size_t parent_len;

    if (!path || !parent)
        return 0;
    parent_len = strlen(parent);
    return strncmp(path, parent, parent_len) == 0 &&
           path[parent_len] == '/';
}

/* A mount of the caller's table whose mnt_parent chain reaches @top. */
static struct vfs_mount *vfs_mount_below(const struct vfs_mount *top)
{
    struct vfs_mount *m;

    for (m = *mount_head(); m; m = m->next)
    {
        if (m != top && vfs_mnt_under(m, top))
            return m;
    }
    return NULL;
}

/*
 * Linux umount_tree() with UMOUNT_PROPAGATE: @victim leaves the caller's
 * table, its copies those of its peers, and each goes once nothing uses it.
 */
static void vfs_detach_mount(struct vfs_mount *victim, char *path, char *scratch)
{
    strcpy(path, victim->path);
    vfs_mount_unlink(victim);
    propagate_umount(find_mount(path), path, scratch);
}

/*
 * Linux do_umount(): a cwd or a root inside @m, a mount below it or a file
 * in use keeps it busy. Its cached names go first
 * (shrink_dcache_for_umount()); the root of the mount holds one inode. Only
 * the last mount of a filesystem (of any namespace, or a bind) unmounts it.
 */
static int vfs_mount_busy(struct vfs_mount *m)
{
    return refcount_read(&m->mnt_count) > 0 || vfs_mount_below(m) ||
           !vfs_sb_idle(m);
}

static int vfs_umount_locked(const char *path, int flags)
{
    char *mount_path __free(kfree) = kmalloc(VFS_PATH_MAX);
    char *scratch __free(kfree) = kmalloc(PNODE_SCRATCH);
    struct vfs_mount *victim;
    struct vfs_mount *below;
    struct vfs_mount *m;
    int ret;

    if (!mount_path || !scratch)
        return -ENOMEM;
    if (!path)
        return -EINVAL;
    if (!may_mount())
        return -EPERM;

    ret = vfs_validate_path(path);
    if (ret != 0)
        return ret;

    normalize_mount_path(path, mount_path, VFS_PATH_MAX);
    victim = mount_at(mount_path);
    if (!victim)
        return -EINVAL; /* no mount point */
    if (victim->mnt_locked & MNT_LOCKED)
        return -EINVAL;
    if ((flags & IR0_MNT_FORCE) && !sb_admin(victim->sb))
        return -EPERM;
    if (strcmp(mount_path, "/") == 0)
    {
        struct vfs_mount *under;

        /*
         * Linux pivot_root(".", "."): the old root is stacked on /.
         * umount2(".", MNT_DETACH) peels that top mount. A lone root
         * stays busy.
         */
        under = NULL;
        for (m = *mount_head(); m; m = m->next)
        {
            if (m != victim && strcmp(m->path, "/") == 0)
            {
                under = m;
                break;
            }
        }
        if (!under)
            return -EBUSY;
    }

    if (flags & IR0_MNT_DETACH)
    {
        while ((below = vfs_mount_below(victim)))
            vfs_detach_mount(below, mount_path, scratch);
        vfs_detach_mount(victim, mount_path, scratch);
        return 0;
    }
    if (vfs_mount_busy(victim))
        return -EBUSY;
    if ((flags & IR0_MNT_EXPIRE) && !victim->mnt_expiry_mark)
    {
        victim->mnt_expiry_mark = 1;
        return -EAGAIN;
    }
    if (!vfs_unhash_idle(victim))
        return -EBUSY;
    /* A walk that left it just now can have opened a file: then it waits. */
    vfs_mount_drop(victim);
    propagate_umount(find_mount(mount_path), mount_path, scratch);
    return 0;
}

/* Rewrite @m's path from prefix @from to @to. namespace locked. */
static int vfs_mount_rebase_path(struct vfs_mount *m, const char *from,
                                 const char *to, char *scratch)
{
    size_t flen = strlen(from);
    size_t tlen = strlen(to);
    const char *suf = "";
    size_t slen;
    int n;

    if (strcmp(m->path, from) != 0)
        suf = m->path + flen;
    slen = strlen(suf);
    if (tlen + slen >= VFS_PATH_MAX)
        return -ENAMETOOLONG;
    n = snprintf(scratch, VFS_PATH_MAX, "%s%s", to, suf);
    if (n < 0 || (size_t)n >= VFS_PATH_MAX)
        return -ENAMETOOLONG;
    memcpy(m->path, scratch, (size_t)n + 1);
    return 0;
}

int vfs_move_mount(const char *source, const char *target)
{
    namespace_t ns_held __free(namespace) = namespace_begin();
    char *src_path __free(kfree) = kmalloc(VFS_PATH_MAX);
    char *dst_path __free(kfree) = kmalloc(VFS_PATH_MAX);
    char *scratch __free(kfree) = kmalloc(VFS_PATH_MAX);
    struct vfs_mount **tree __free(kfree) = NULL;
    struct vfs_mount *victim;
    struct vfs_mount *parent;
    struct vfs_mount *m;
    size_t n = 0;
    size_t cap = 1;
    unsigned long flags;
    int ret;

    if (!src_path || !dst_path || !scratch)
        return -ENOMEM;
    if (!source || !target)
        return -EINVAL;
    if (!may_mount())
        return -EPERM;

    ret = vfs_validate_path(source);
    if (ret == 0)
        ret = vfs_validate_path(target);
    if (ret != 0)
        return ret;

    normalize_mount_path(source, src_path, VFS_PATH_MAX);
    normalize_mount_path(target, dst_path, VFS_PATH_MAX);
    if (strcmp(src_path, "/") == 0 || strcmp(src_path, dst_path) == 0)
        return -EINVAL;
    if (vfs_path_at_or_below(dst_path, src_path))
        return -ELOOP;

    victim = mount_at(src_path);
    if (!victim || (victim->mnt_locked & MNT_LOCKED))
        return -EINVAL;
    {
        stat_t st;

        ret = vfs_stat(dst_path, &st);
        if (ret != 0)
            return ret;
        if (!S_ISDIR(st.st_mode))
            return -ENOTDIR;
    }

    /* Linux do_move_mount(): the mount this one sits on must not be shared. */
    parent = victim->mnt_parent;
    if (parent && parent->mnt_group_id)
        return -EINVAL;

    for (m = *mount_head(); m; m = m->next)
    {
        if (m != victim && vfs_mnt_under(m, victim))
            cap++;
    }
    tree = kmalloc(cap * sizeof(*tree));
    if (!tree)
        return -ENOMEM;
    tree[n++] = victim;
    for (m = *mount_head(); m; m = m->next)
    {
        if (m != victim && vfs_mnt_under(m, victim))
            tree[n++] = m;
    }

    flags = mount_write_lock();
    for (n = 0; n < cap; n++)
    {
        ret = vfs_mount_rebase_path(tree[n], src_path, dst_path, scratch);
        if (ret != 0)
        {
            while (n > 0)
            {
                n--;
                (void)vfs_mount_rebase_path(tree[n], dst_path, src_path,
                                            scratch);
            }
            mount_write_unlock(current_mnt_ns(), flags);
            return ret;
        }
    }
    victim->mnt_parent = vfs_parent_for_new(current_mnt_ns(), victim->path,
                                            victim);
    mount_write_unlock(current_mnt_ns(), flags);
    ret = vfs_mount_propagate(tree, cap);
    if (ret == 0)
        vfs_mnt_ns_changed();
    return ret;
}

static int vfs_pivot_mount_path(const struct vfs_mount *m,
                                const struct vfs_mount *new_mount,
                                const char *new_root, const char *old_root,
                                char *out, size_t out_size)
{
    const char *suffix;
    size_t old_len;
    size_t suffix_len;

    if (m == new_mount)
    {
        if (out_size < 2)
            return -ENAMETOOLONG;
        out[0] = '/';
        out[1] = '\0';
        return 0;
    }
    if (vfs_path_below(m->path, new_root))
    {
        suffix = m->path + strlen(new_root);
        if (strlen(suffix) + 1 > out_size)
            return -ENAMETOOLONG;
        memcpy(out, suffix, strlen(suffix) + 1);
        return 0;
    }

    suffix = strcmp(m->path, "/") == 0 ? "" : m->path;
    old_len = strlen(old_root);
    suffix_len = strlen(suffix);
    if (old_len + suffix_len + 1 > out_size)
        return -ENAMETOOLONG;
    memcpy(out, old_root, old_len);
    memcpy(out + old_len, suffix, suffix_len + 1);
    return 0;
}

int vfs_pivot_root(const char *new_root, const char *put_old)
{
    namespace_t ns_held __free(namespace) = namespace_begin();
    char *new_path __free(kfree) = kmalloc(VFS_PATH_MAX);
    if (!new_path)
        return -ENOMEM;
    char *old_path __free(kfree) = kmalloc(VFS_PATH_MAX);
    if (!old_path)
        return -ENOMEM;
    char *candidate __free(kfree) = kmalloc(VFS_PATH_MAX);
    if (!candidate)
        return -ENOMEM;
    char *other_path __free(kfree) = kmalloc(VFS_PATH_MAX);
    if (!other_path)
        return -ENOMEM;
    struct vfs_mount *new_mount;
    struct vfs_mount *m;
    struct vfs_mount *other;
    stat_t st;
    size_t new_len;
    unsigned long flags;

    if (!new_root || !put_old)
        return -EINVAL;
    if (!may_mount())
        return -EPERM;
    if (vfs_validate_path(new_root) != 0 || vfs_validate_path(put_old) != 0)
        return -EINVAL;
    normalize_mount_path(new_root, new_path, VFS_PATH_MAX);
    normalize_mount_path(put_old, old_path, VFS_PATH_MAX);
    if (strcmp(new_path, "/") == 0)
        return -EBUSY;
    new_len = strlen(new_path);
    /* pivot_root(2): put_old is at or underneath new_root. */
    if (strcmp(old_path, new_path) != 0 &&
        (strncmp(old_path, new_path, new_len) != 0 ||
         old_path[new_len] != '/'))
        return -EINVAL;
    if (vfs_stat(new_path, &st) != 0 || !S_ISDIR(st.st_mode) ||
        vfs_stat(old_path, &st) != 0 || !S_ISDIR(st.st_mode))
        return -ENOTDIR;
    if (!mount_at("/"))
        return -EINVAL;
    new_mount = mount_at(new_path);
    if (!new_mount || (new_mount->mnt_locked & MNT_LOCKED))
        return -EINVAL;

    /*
     * systemd mount_switch_root() calls pivot_root(".", ".") after
     * chdir(new_root). The old root then stacks on / until umount.
     */
    if (strcmp(old_path, new_path) == 0)
    {
        struct path old_fs_root;
        struct path new_fs_root;
        struct vfs_mount *old_root_mnt = mount_at("/");
        struct vfs_mount **link;
        size_t prefix = strlen(new_path);

        if (!old_root_mnt || old_root_mnt == new_mount)
            return -EBUSY;
        old_fs_root.mnt = old_root_mnt;
        old_fs_root.dentry = old_root_mnt->mnt_root;
        flags = mount_write_lock();
        for (m = *mount_head(); m; m = m->next)
        {
            if (m == new_mount)
            {
                m->path[0] = '/';
                m->path[1] = '\0';
            }
            else if (vfs_path_below(m->path, new_path))
            {
                const char *suffix = m->path + prefix;

                /* Shorter than it was. */
                memmove(m->path, suffix, strlen(suffix) + 1);
            }
        }
        new_mount->mnt_parent = NULL;
        old_root_mnt->mnt_parent = new_mount;
        for (link = mount_head(); *link != old_root_mnt; link = &(*link)->next)
            ;
        *link = old_root_mnt->next;
        old_root_mnt->next = *mount_head();
        *mount_head() = old_root_mnt;
        mount_write_unlock(current_mnt_ns(), flags);
        new_fs_root.mnt = mntget(new_mount);
        new_fs_root.dentry = dget(new_mount->mnt_root);
        chroot_fs_refs(&old_fs_root, &new_fs_root);
        path_put(&new_fs_root);
        return 0;
    }

    for (m = *mount_head(); m; m = m->next)
    {
        int ret = vfs_pivot_mount_path(m, new_mount, new_path,
                                       old_path + new_len,
                                       candidate, VFS_PATH_MAX);
        if (ret != 0)
            return ret;
        for (other = *mount_head(); other != m; other = other->next)
        {
            ret = vfs_pivot_mount_path(other, new_mount, new_path,
                                       old_path + new_len,
                                       other_path, VFS_PATH_MAX);
            if (ret != 0)
                return ret;
            if (strcmp(candidate, other_path) == 0)
                return -EBUSY;
        }
    }

    {
        struct path old_fs_root;
        struct path new_fs_root;
        struct vfs_mount *old_root_mnt = mount_at("/");

        old_fs_root.mnt = old_root_mnt;
        old_fs_root.dentry = old_root_mnt ? old_root_mnt->mnt_root : NULL;
        flags = mount_write_lock();
        for (m = *mount_head(); m; m = m->next)
        {
            /* It fitted in the look above. */
            (void)vfs_pivot_mount_path(m, new_mount, new_path,
                                       old_path + new_len,
                                       candidate, VFS_PATH_MAX);
            strncpy(m->path, candidate, sizeof(m->path) - 1);
            m->path[sizeof(m->path) - 1] = '\0';
        }
        for (m = *mount_head(); m; m = m->next)
            m->mnt_parent = vfs_parent_for_new(current_mnt_ns(), m->path, m);
        mount_write_unlock(current_mnt_ns(), flags);
        /* Linux path_pivot_root(): tasks on the old root take the new one. */
        new_fs_root.mnt = mntget(new_mount);
        new_fs_root.dentry = dget(new_mount->mnt_root);
        chroot_fs_refs(&old_fs_root, &new_fs_root);
        path_put(&new_fs_root);
    }
    vfs_mnt_ns_changed();
    return 0;
}

/*
 * Mount the configured root; when that is impossible, fall back to a tmpfs
 * root (an error if tmpfs is not built in either).
 */
static int vfs_mount_fallback_root(const char *why)
{
    int ret;

    klog_info("VFS", why);
    ret = vfs_mount("none", "/", "tmpfs", NULL);
    if (ret != 0) {
        klog_error("VFS", "tmpfs fallback root failed");
        return ret;
    }
    klog_info("VFS", "tmpfs root mounted (fallback)");
    return 0;
}

/*
 * Mount the root disk with the configured type, or with whichever says that
 * the disk is its own: -EINVAL is "not mine", and a mount writes nothing then
 * (Linux mount_root_generic()).
 */
static int vfs_mount_root_disk(const char *dev, const char *fstype)
{
    const struct file_system_type *ft;
    int ret = vfs_mount(dev, "/", fstype, NULL);

    for (ft = vfs_get_fstypes(); ret == -EINVAL && ft; ft = ft->next)
    {
        if (!(ft->fs_flags & FS_REQUIRES_DEV) || strcmp(ft->name, fstype) == 0)
            continue;
        ret = vfs_mount(dev, "/", ft->name, NULL);
        if (ret == 0)
            klog_info_fmt("VFS", "root is %s, not the configured %s",
                          ft->name, fstype);
    }
    return ret;
}

int vfs_init_root(void)
{
    const char *root_fs = CONFIG_ROOT_FILESYSTEM;
    struct ir0_block_info info;
    char root_dev_path[64];
    int ret;
    dev_t root_dev;

    klog_info("VFS", "Initializing VFS...");
    ret = vfs_init();
    if (ret != 0) {
        klog_error("VFS", "vfs_init failed");
        return ret;
    }
    klog_info("VFS", "vfs_init OK (builtin filesystems registered)");

    /* A missing disk only matters when the root type is built in. */
    root_dev = early_lookup_bdev(ir0_cmdline_root_device());
    if (ir0_block_get_info(root_dev, &info) == 0)
        snprintf(root_dev_path, sizeof(root_dev_path), "/dev/%s", info.name);
    else if (!vfs_find_fstype(root_fs))
        snprintf(root_dev_path, sizeof(root_dev_path), "/dev/%s",
                 ir0_cmdline_root_device());
    else {
        klog_error("VFS", "No block device configured for root available");
        return vfs_mount_fallback_root("falling back to tmpfs root (block device missing)");
    }

    klog_info("VFS", "Mounting root filesystem...");
    ret = vfs_mount_root_disk(root_dev_path, root_fs);
    if (ret != 0)
        return vfs_mount_fallback_root("configured root mount failed, falling back to tmpfs root");
    klog_info("VFS", "vfs_mount OK (configured root)");
    return 0;
}

int vfs_statfs(const char *path, struct ir0_statfs *buf)
{
	namespace_t ns_held __free(namespace) = namespace_begin();
	struct vfs_mount *m;
	int ret;

	if (!path || !buf)
		return -EINVAL;
	ret = vfs_validate_path(path);
	if (ret != 0)
		return ret;

	m = vfs_find_mount(path);
	if (!m || !m->fs || !m->fs->name)
	{
		mntput(m);
		return -ENODEV;
	}

	memset(buf, 0, sizeof(*buf));
	if (m->fs->s_op->statfs)
	{
		ret = m->fs->s_op->statfs(m->sb, buf);
	}
	else
	{
		/* No statfs: honest empty stats (df skips f_blocks==0 unless -a). */
		buf->f_bsize = 1024;
		buf->f_frsize = 1024;
		buf->f_namelen = 255;
	}
	mntput(m);
	return ret;
}

/* ------------------------------------------------------------------ */
/*  Mount namespaces                                                   */
/* ------------------------------------------------------------------ */

void get_mnt_ns(struct mnt_namespace *ns)
{
    refcount_inc(&ns->count);
}

void put_mnt_ns(struct mnt_namespace *ns)
{
    unsigned long flags;

    if (!ns || !refcount_dec_and_test(&ns->count))
        return;
    /* Who has the tables locked may be walking them: later. */
    flags = ir0_spin_lock_irqsave(&reap_lock);
    ns->next_dead = dead_mnt_ns;
    dead_mnt_ns = ns;
    ir0_spin_unlock_irqrestore(&reap_lock, flags);
    vfs_reap_later();
}

/*
 * Linux copy_tree() without CL_COPY_MNT_NS_FILE: the mounts of mount
 * namespaces of the new @ns go, or two could hold each other.
 */
static void vfs_drop_mnt_ns_mounts(struct mnt_namespace *ns)
{
    struct vfs_mount **link = &ns->mounts;
    struct vfs_mount *m;

    while ((m = *link) != NULL)
    {
        if (!vfs_mount_is_mnt_ns(m))
        {
            link = &m->next;
            continue;
        }
        *link = m->next;
        vfs_mount_drop(m);
    }
}

struct vfs_mount *vfs_mount_copy(const struct vfs_mount *m)
{
    struct vfs_mount *c = kmalloc(sizeof(*c));

    if (!c)
        return NULL;
    memcpy(c, m, sizeof(*c));
    /* Linux clone_mnt(): a copy is a mount of its own, with its own id. */
    c->mnt_id = vfs_new_mount_id();
    refcount_set(&c->mnt_count, 0);
    atomic_set(&c->mnt_writers, 0);
    if (c->sb)
        c->sb->s_count++;
    c->mnt_root = dget(m->mnt_root);
    c->next = NULL;
    return c;
}

int copy_mnt_ns(unsigned long flags, struct user_namespace *user_ns,
		struct mnt_namespace *old,
                struct fs_struct *new_fs, struct mnt_namespace **out)
{
    struct mnt_namespace *ns;
    struct vfs_mount **tail;
    const struct vfs_mount *m;
    int ret;

    if (!(flags & CLONE_NEWNS))
    {
        get_mnt_ns(old);
        *out = old;
        return 0;
    }
    ns = kcalloc(1, sizeof(*ns));
    if (!ns)
        return -ENOMEM;
    ret = ns_common_init(&ns->ns, &mntns_operations, user_ns);
    if (ret != 0)
    {
        kfree(ns);
        return ret;
    }
    refcount_set(&ns->count, 1);
    init_waitqueue_head(&ns->poll);
    namespace_lock();
    tail = &ns->mounts;
    for (m = old->mounts; m; m = m->next)
    {
        struct vfs_mount *c = vfs_mount_copy(m);

        if (!c)
        {
            while ((c = ns->mounts) != NULL)
            {
                ns->mounts = c->next;
                vfs_mount_free(c);
            }
            namespace_unlock();
            ns_common_free(&ns->ns);
            kfree(ns);
            return -ENOMEM;
        }
        *tail = c;
        tail = &c->next;
    }
    /* clone_mnt() keeps the tree: each copy's parent is the copy of the old. */
    {
        const struct vfs_mount *om;
        struct vfs_mount *nm;

        for (om = old->mounts, nm = ns->mounts; om && nm;
             om = om->next, nm = nm->next)
        {
            const struct vfs_mount *op = om->mnt_parent;
            const struct vfs_mount *o;
            struct vfs_mount *n;

            nm->mnt_parent = NULL;
            if (!op)
                continue;
            for (o = old->mounts, n = ns->mounts; o && n;
                 o = o->next, n = n->next)
            {
                if (o == op)
                {
                    nm->mnt_parent = n;
                    break;
                }
            }
        }
    }
    if (user_ns != old->ns.user_ns)
        lock_mnt_tree(ns);
    if (new_fs)
        fs_struct_remap_mounts(new_fs, old->mounts, ns->mounts);
    vfs_drop_mnt_ns_mounts(ns);
    mount_write_unlock(ns, mount_write_lock()); /* its filter */
    ns->next_ns = mnt_ns_list;
    mnt_ns_list = ns;
    namespace_unlock();
    *out = ns;
    return 0;
}

static struct ns_common *mntns_get(struct process *task)
{
    struct nsproxy *nsproxy = task_get_nsproxy(task);
    struct mnt_namespace *ns;

    if (!nsproxy)
        return NULL;
    ns = nsproxy->mnt_ns;
    get_mnt_ns(ns);
    put_nsproxy(nsproxy);
    return &ns->ns;
}

static void mntns_put(struct ns_common *ns)
{
    put_mnt_ns(ns_container(ns, struct mnt_namespace));
}

/* Linux mntns_install() without user namespaces: @nsproxy gets @new. */
static int mntns_install(struct nsproxy *nsproxy, struct ns_common *new)
{
    struct mnt_namespace *ns = ns_container(new, struct mnt_namespace);

    get_mnt_ns(ns);
    put_mnt_ns(nsproxy->mnt_ns);
    nsproxy->mnt_ns = ns;
    return 0;
}

const struct proc_ns_operations mntns_operations = {
    .name = "mnt",
    .type = CLONE_NEWNS,
    .get = mntns_get,
    .put = mntns_put,
    .install = mntns_install,
};

struct mnt_namespace *task_get_mnt_ns(struct process *p)
{
    struct ns_common *ns = mntns_get(p);

    return ns ? ns_container(ns, struct mnt_namespace) : NULL;
}

/* ------------------------------------------------------------------ */
/*  Propagation types                                                  */
/* ------------------------------------------------------------------ */

/* @m has a peer with its group in some namespace. namespace locked. */
static int vfs_mount_has_peer(const struct vfs_mount *m)
{
    const struct mnt_namespace *ns;
    const struct vfs_mount *p;

    for (ns = mnt_ns_list; ns; ns = ns->next_ns)
        for (p = ns->mounts; p; p = p->next)
            if (p != m && p->mnt_group_id == m->mnt_group_id)
                return 1;
    return 0;
}

/* Linux change_mnt_propagation() of @m to @type. namespace locked. */
static void vfs_mount_set_propagation(struct vfs_mount *m, unsigned long type)
{
    if (type == IR0_MS_SHARED)
    {
        if (!m->mnt_group_id)
            m->mnt_group_id = vfs_new_group_id();
        m->mnt_unbindable = 0;
        return;
    }
    /* Linux do_make_slave(): a shared mount is a slave of its peers. */
    if (type == IR0_MS_SLAVE && m->mnt_group_id && vfs_mount_has_peer(m))
        m->mnt_master = m->mnt_group_id;
    else if (type != IR0_MS_SLAVE)
        m->mnt_master = 0;
    m->mnt_group_id = 0;
    m->mnt_unbindable = type == IR0_MS_UNBINDABLE;
}

int vfs_change_propagation(const char *path, unsigned long flags)
{
    namespace_t ns_held __free(namespace) = namespace_begin();
    char *mount_path __free(kfree) = kmalloc(VFS_PATH_MAX);
    unsigned long type = flags & IR0_MS_PROPAGATION;
    struct vfs_mount *top;
    size_t len;
    int ret;

    if (!mount_path)
        return -ENOMEM;
    if (!path)
        return -EINVAL;
    if (!may_mount())
        return -EPERM;
    /* Linux flags_to_propagation_type(): exactly one type. */
    if (!type || (type & (type - 1)))
        return -EINVAL;
    ret = vfs_validate_path(path);
    if (ret != 0)
        return ret;
    normalize_mount_path(path, mount_path, VFS_PATH_MAX);
    /* Linux do_change_type(): only the root of a mount. */
    len = strlen(mount_path);
    top = mount_at(mount_path);
    if (!top)
        return -EINVAL;
    vfs_mount_set_propagation(top, type);
    if (!(flags & IR0_MS_REC))
    {
        vfs_mnt_ns_changed();
        return 0;
    }
    for (struct vfs_mount *m = *mount_head(); m; m = m->next)
    {
        if (m != top && (len == 1 || (strncmp(m->path, mount_path, len) == 0 &&
                                      m->path[len] == '/')))
            vfs_mount_set_propagation(m, type);
    }
    vfs_mnt_ns_changed();
    return 0;
}
