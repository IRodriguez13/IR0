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
 * Who looks a mount up takes mount_lock, counts what it found and lets go: no
 * other lock is taken with it. Who changes a table (the list or the tree) takes
 * it for the change, and is the only one: namespace_lock(). mount_seq is odd
 * meanwhile, for a walk without the lock.
 */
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

/* @m is @top or sits on it through mnt_parent (Linux next_mnt()). */
static int vfs_mnt_under(const struct vfs_mount *m, const struct vfs_mount *top)
{
    for (; m; m = m->mnt_parent)
        if (m == top)
            return 1;
    return 0;
}

/* The mount on @dentry as @parent shows it, or NULL (Linux __lookup_mnt()). */
static struct vfs_mount *child_mount(const struct vfs_mount *parent,
                                     const struct dentry *dentry)
{
    struct vfs_mount *m;

    if (!d_mountpoint(dentry))
        return NULL;
    for (m = rcu_dereference(parent->mnt_mounts); m;
         m = rcu_dereference(m->mnt_child))
        if (READ_ONCE(m->mnt_mountpoint) == dentry)
            return m;
    return NULL;
}

/* @m, or the last of the mounts one over another on its root. */
static struct vfs_mount *top_mount(struct vfs_mount *m)
{
    struct vfs_mount *over = m;

    while (over)
    {
        m = over;
        over = child_mount(m, m->mnt_root);
    }
    return m;
}

struct vfs_mount *lookup_mnt_rcu(const struct vfs_mount *parent,
                                 const struct dentry *dentry)
{
    return top_mount(child_mount(parent, dentry));
}

struct vfs_mount *lookup_mnt(const struct vfs_mount *parent,
                             const struct dentry *dentry)
{
    struct vfs_mount *m;
    unsigned long flags;

    if (!d_mountpoint(dentry))
        return NULL;
    flags = ir0_spin_lock_irqsave(&mount_lock);
    m = mntget(lookup_mnt_rcu(parent, dentry));
    ir0_spin_unlock_irqrestore(&mount_lock, flags);
    return m;
}

struct vfs_mount *root_mnt_rcu(void)
{
    return top_mount(READ_ONCE(current_mnt_ns()->root));
}

struct vfs_mount *root_mnt(void)
{
    unsigned long flags = ir0_spin_lock_irqsave(&mount_lock);
    struct vfs_mount *m = mntget(root_mnt_rcu());

    ir0_spin_unlock_irqrestore(&mount_lock, flags);
    return m;
}

int is_local_mountpoint(const struct dentry *dentry)
{
    const struct vfs_mount *m;
    unsigned long flags;

    if (!d_mountpoint(dentry))
        return 0;
    flags = ir0_spin_lock_irqsave(&mount_lock);
    for (m = *mount_head(); m && m->mnt_mountpoint != dentry; m = m->next)
        ;
    ir0_spin_unlock_irqrestore(&mount_lock, flags);
    return m != NULL;
}

unsigned long mount_write_lock(void)
{
    unsigned long flags = ir0_spin_lock_irqsave(&mount_lock);

    write_seqcount_begin(&mount_seq);
    /* A walk counts a mount, then looks at mount_seq: one of us sees it. */
    smp_mb();
    return flags;
}

void mount_write_unlock(unsigned long flags)
{
    write_seqcount_end(&mount_seq);
    ir0_spin_unlock_irqrestore(&mount_lock, flags);
}

/*
 * mount_write_lock() held. @m goes on @dentry of @parent, whose reference and
 * d_set_mounted() it takes over.
 */
static void mnt_hang(struct vfs_mount *m, struct vfs_mount *parent,
                     struct dentry *dentry)
{
    WRITE_ONCE(m->mnt_mountpoint, dentry);
    m->mnt_parent = parent;
    m->mnt_child = parent->mnt_mounts;
    rcu_assign_pointer(parent->mnt_mounts, m);
}

/*
 * mount_write_lock() held. @m leaves its place: the mountpoint, to be given to
 * mountpoint_put() after the unlock, or NULL.
 */
static struct dentry *mnt_unhang(struct vfs_mount *m)
{
    struct dentry *dentry = m->mnt_mountpoint;
    struct vfs_mount **link;

    if (!m->mnt_parent)
        return NULL;
    link = &m->mnt_parent->mnt_mounts;
    while (*link != m)
        link = &(*link)->mnt_child;
    rcu_assign_pointer(*link, m->mnt_child);
    m->mnt_parent = NULL;
    WRITE_ONCE(m->mnt_mountpoint, NULL);
    return dentry;
}

static void mountpoint_put(struct dentry *dentry)
{
    if (!dentry)
        return;
    d_clear_mounted(dentry);
    dput(dentry);
}

int mnt_attach(struct mnt_namespace *ns, struct vfs_mount *m,
               struct vfs_mount *parent, struct dentry *dentry)
{
    unsigned long flags;
    int ret = parent ? d_set_mounted(dentry) : 0;

    if (ret != 0)
        return ret;
    dget(parent ? dentry : NULL);
    flags = mount_write_lock();
    if (parent)
        mnt_hang(m, parent, dentry);
    else
        WRITE_ONCE(ns->root, m);
    m->next = ns->mounts;
    ns->mounts = m;
    mount_write_unlock(flags);
    return 0;
}

/* mount_write_lock() held. @m out of the table of @ns; as mnt_unhang(). */
static struct dentry *mnt_unhash(struct mnt_namespace *ns, struct vfs_mount *m)
{
    struct vfs_mount **link = &ns->mounts;

    while (*link && *link != m)
        link = &(*link)->next;
    if (*link)
        *link = m->next;
    if (ns->root == m)
        WRITE_ONCE(ns->root, NULL);
    return mnt_unhang(m);
}

void mnt_remove(struct mnt_namespace *ns, struct vfs_mount *m)
{
    unsigned long flags = mount_write_lock();
    struct dentry *dentry = mnt_unhash(ns, m);

    mount_write_unlock(flags);
    mountpoint_put(dentry);
    vfs_mount_drop(m);
}

unsigned int mount_seq_begin(void)
{
    return read_seqcount_begin(&mount_seq);
}

int mount_seq_retry(unsigned int seq)
{
    return read_seqcount_retry(&mount_seq, seq);
}

/*
 * The mount @path is on, or with a last name that does not exist the one that
 * its directory is on.
 */
struct vfs_mount *vfs_find_mount(const char *path)
{
    struct nameidata nd;
    struct vfs_mount *m;
    int ret = vfs_path_walk(path, 0, &nd);

    if (ret == -ENOENT)
    {
        vfs_path_release(&nd);
        ret = vfs_path_walk(path, LOOKUP_PARENT, &nd);
    }
    m = ret == 0 ? mntget(nd.mnt) : NULL;
    vfs_path_release(&nd);
    return m;
}

/*
 * What @path names, for a mount operation: the namespace is locked, so the
 * mount stays without a reference, which would make it busy. @dentry has one.
 */
static int mount_path(const char *path, unsigned int flags,
                      struct vfs_mount **mnt, struct dentry **dentry)
{
    struct nameidata nd;
    int ret = vfs_validate_path(path);

    *mnt = NULL;
    *dentry = NULL;
    if (ret != 0)
        return ret;
    ret = vfs_path_walk(path, flags, &nd);
    if (ret == 0)
    {
        *mnt = nd.mnt;
        *dentry = dget(nd.dentry);
    }
    vfs_path_release(&nd);
    return ret;
}

/* The same for the root of a mount: -EINVAL for anything else. */
static int mount_root_path(const char *path, unsigned int flags,
                           struct vfs_mount **mnt)
{
    struct dentry *dentry;
    int ret = mount_path(path, flags, mnt, &dentry);

    if (ret == 0 && dentry != (*mnt)->mnt_root)
        ret = -EINVAL;
    dput(dentry);
    return ret;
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
    const size_t end = pos;
    const struct vfs_mount *p;
    unsigned int seq;
    int ret;

    rcu_read_lock();
    do
    {
        const struct vfs_mount *parent;

        seq = read_seqcount_begin(&mount_seq);
        ret = (int)end;
        for (p = m; ret >= 0 && (parent = READ_ONCE(p->mnt_parent)) != NULL;
             p = parent)
        {
            const struct dentry *dentry = READ_ONCE(p->mnt_mountpoint);

            /* Both of one place, or this is not the last time around. */
            if (!dentry || read_seqcount_retry(&mount_seq, seq))
                break;
            ret = dentry_path(dentry, parent->mnt_root, buf, (size_t)ret);
        }
    } while (read_seqcount_retry(&mount_seq, seq));
    rcu_read_unlock();
    return ret;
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
bool mnt_may_suid(const struct vfs_mount *m)
{
    return m && m->fs && m->fs->s_op && !(m->flags & IR0_MS_NOSUID);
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
    init_mnt_ns.root = NULL;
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

/* @m leaves the caller's table if nobody holds it: a walk may, meanwhile. */
static int vfs_unhash_idle(struct vfs_mount *m)
{
    unsigned long flags = mount_write_lock();
    int idle = refcount_read(&m->mnt_count) == 0;
    struct dentry *dentry = idle ? mnt_unhash(current_mnt_ns(), m) : NULL;

    mount_write_unlock(flags);
    mountpoint_put(dentry);
    return idle;
}

/*
 * @tree, @n mounts just put in the caller's table (the first one on a
 * directory of another mount, the rest below it, each after what it is on), go
 * to the peers and slaves of that mount; on an error they are taken away again.
 */
static int vfs_mount_propagate(struct vfs_mount *const *tree, size_t n)
{
    int ret = propagate_mnt(tree, n);

    while (ret != 0 && n > 0)
        mnt_remove(current_mnt_ns(), tree[--n]);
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

int mnt_place(struct vfs_mount *m, struct vfs_mount *parent,
              struct dentry *dentry)
{
    unsigned long flags;
    int ret = d_set_mounted(dentry);

    if (ret != 0)
        return ret;
    dget(dentry);
    flags = mount_write_lock();
    mnt_hang(m, parent, dentry);
    mount_write_unlock(flags);
    return 0;
}

void mnt_join(struct mnt_namespace *ns, struct vfs_mount *const *tree, size_t n)
{
    unsigned long flags = mount_write_lock();
    size_t i;

    for (i = 0; i < n; i++)
    {
        tree[i]->next = ns->mounts;
        ns->mounts = tree[i];
    }
    mount_write_unlock(flags);
}

void mnt_discard(struct vfs_mount *m)
{
    unsigned long flags = mount_write_lock();
    struct dentry *dentry = mnt_unhang(m);

    mount_write_unlock(flags);
    mountpoint_put(dentry);
    vfs_mount_drop(m);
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
    while (ns->mounts)
    {
        /* Not one that others are on. */
        for (m = ns->mounts; m->mnt_mounts; m = m->mnt_mounts)
            ;
        mnt_remove(ns, m);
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

static int vfs_bind_locked(const char *source, const char *target,
                           unsigned long flags, struct file_system_type *type);

/* The first mount of a namespace has nothing to be on. */
static int vfs_mount_target(const char *path, struct vfs_mount **mnt,
                            struct dentry **dentry)
{
    if (*mount_head())
        return mount_path(path, LOOKUP_FOLLOW, mnt, dentry);
    *mnt = NULL;
    *dentry = NULL;
    return strcmp(path, "/") == 0 ? 0 : -ENOENT;
}

static int vfs_mount_locked(const char *dev, const char *path,
                            const char *fstype, const char *data)
{
    const struct fs_context fc = { .source = dev, .options = data };
    struct dentry *dentry __free(dput) = NULL;
    struct vfs_mount *on;

    if (!fstype || !path)
        return -EINVAL;
    if (!may_mount())
        return -EPERM;

    int ret = vfs_validate_path(path);
    if (ret != 0)
        return ret;

    /* Linux do_new_mount(): an unknown type is -ENODEV before anything else. */
    struct file_system_type *ft = vfs_find_fstype(fstype);
    if (!ft)
        return -ENODEV;
    if (!ns_capable(mount_user_ns(ft), CAP_SYS_ADMIN))
        return -EPERM;
    if (ft->view_of)
        return vfs_bind_locked(ft->view_of, path, 0, ft);

    ret = vfs_mount_target(path, &on, &dentry);
    if (ret != 0)
        return ret;
    /*
     * Linux do_new_mount() stacks a new mount on an occupied
     * mountpoint. systemd's sd-mkdcreds mounts a private tmpfs
     * (or ramfs) on /dev/shm; EBUSY there made every service
     * that sets up credentials fail with EPROTO.
     * A single-instance type mounted where it is changes nothing.
     */
    if (on && dentry == on->mnt_root && on->fs == ft &&
        (ft->fs_flags & FS_SINGLE_INSTANCE) &&
        (!ft->test_super || ft->test_super(on->sb)))
        return 0;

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
    refcount_set(&m->mnt_count, 0);
    atomic_set(&m->mnt_writers, 0);

    if (dev) {
        strncpy(m->dev, dev, sizeof(m->dev) - 1);
        m->dev[sizeof(m->dev) - 1] = '\0';
    } else {
        m->dev[0] = '\0';
    }
    m->fs = ft;
    m->flags = vfs_default_mount_flags(ft);

    ret = mount_too_revealing(ft, m);
    if (ret == 0)
        ret = ft->fill_super(m->sb, &fc);
    if (ret == 0)
    {
        m->mnt_root = vfs_mount_root_dentry(m);
        if (!m->mnt_root)
            ret = -ENOMEM;
    }
    if (ret == 0)
        ret = mnt_attach(current_mnt_ns(), m, on, dentry);
    if (ret != 0)
    {
        vfs_mount_free(m);
        return ret;
    }
    return vfs_mount_propagate(&m, 1);
}

/*
 * Linux copy_tree(): copies of the mounts below the directory @dir of @src, at
 * the same places below @tree[0], a copy of @src, in @tree after that one, each
 * after what it is on (room for @cap). An unbindable one stays out with what is
 * below it. They are in no table yet. How many there are now, or -errno with
 * only @tree[0] left.
 */
static int copy_tree(const struct vfs_mount *src, const struct dentry *dir,
                     struct vfs_mount **tree, size_t cap)
{
    const struct vfs_mount **from __free(kfree) = kmalloc(cap * sizeof(*from));
    size_t n = 1;
    int ret = 0;
    size_t i;

    if (!from)
        return -ENOMEM;
    from[0] = src;
    for (i = 0; ret == 0 && i < n; i++)
    {
        const struct vfs_mount *m;

        for (m = from[i]->mnt_mounts; ret == 0 && m; m = m->mnt_child)
        {
            struct vfs_mount *c;

            if (i == 0 && (m->mnt_mountpoint == dir ||
                           !d_is_below(m->mnt_mountpoint, dir)))
                continue;
            if (m->mnt_unbindable)
            {
                /* It would show what the locked one hides. */
                ret = (m->mnt_locked & MNT_LOCKED) ? -EPERM : 0;
                continue;
            }
            c = n < cap ? vfs_mount_copy(m) : NULL;
            ret = c ? 0 : -ENOMEM;
            if (ret != 0)
                break;
            from[n] = m;
            tree[n++] = c;
            ret = mnt_place(c, tree[i], m->mnt_mountpoint);
        }
    }
    while (ret != 0 && n > 1)
        mnt_discard(tree[--n]);
    return ret != 0 ? ret : (int)n;
}

/*
 * A bind of the directory @dir of @m without the locked mounts on it would show
 * what they cover (Linux has_locked_children()).
 */
static int has_locked_children(const struct vfs_mount *m,
                               const struct dentry *dir)
{
    const struct vfs_mount *c;

    for (c = m->mnt_mounts; c; c = c->mnt_child)
        if ((c->mnt_locked & MNT_LOCKED) && c->mnt_mountpoint != dir &&
            d_is_below(c->mnt_mountpoint, dir))
            return 1;
    return 0;
}

/* How many mounts the caller's table has. */
static size_t mount_count(void)
{
    const struct vfs_mount *m;
    size_t n = 0;

    for (m = *mount_head(); m; m = m->next)
        n++;
    return n;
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

/* @dir of the mount @src appears at @target too: vfs_bind_locked(). */
static int bind_dentry(struct vfs_mount *src, struct dentry *dir,
                       const char *target, unsigned long flags,
                       struct file_system_type *type)
{
    struct dentry *dentry __free(dput) = NULL;
    struct vfs_mount **tree __free(kfree) = NULL;
    const size_t cap = mount_count() + 1;
    struct vfs_mount *on;
    int n = 1;
    int ret = mount_path(target, LOOKUP_FOLLOW, &on, &dentry);

    if (ret != 0)
        return ret;
    /* Linux do_loopback(): an unbindable mount is not bound. */
    if (!src->fs || !src->fs->s_op || src->mnt_unbindable ||
        vfs_mnt_ns_loop(dir->d_inode) ||
        (!(flags & IR0_MS_REC) && has_locked_children(src, dir)))
        return -EINVAL;
    tree = kmalloc(cap * sizeof(*tree));
    if (!tree)
        return -ENOMEM;
    /* Linux clone_mnt(): a peer of a shared source, a slave of its master. */
    tree[0] = vfs_mount_copy(src);
    if (!tree[0])
        return -ENOMEM;
    dput(tree[0]->mnt_root);
    tree[0]->mnt_root = dget(dir);
    tree[0]->flags |= IR0_MS_BIND;
    if (type)
        tree[0]->fs = type;
    tree[0]->mnt_locked &= ~MNT_LOCKED;
    if (flags & IR0_MS_REC)
        n = copy_tree(src, dir, tree, cap);
    /*
     * Linux do_loopback() stacks a bind on an occupied mountpoint.
     * systemd-logind bind-mounts the staging root onto itself.
     */
    ret = n > 0 ? mnt_attach(current_mnt_ns(), tree[0], on, dentry) : n;
    if (ret != 0)
    {
        while (n > 1)
            mnt_discard(tree[--n]);
        mnt_discard(tree[0]);
        return ret;
    }
    mnt_join(current_mnt_ns(), tree + 1, (size_t)n - 1);
    return vfs_mount_propagate(tree, (size_t)n);
}

/* vfs_bind_mount(); with @type the new mount names it as its own. */
static int vfs_bind_locked(const char *source, const char *target,
                           unsigned long flags, struct file_system_type *type)
{
    struct dentry *dir __free(dput) = NULL;
    struct vfs_mount *src;
    int ret;

    if (!source || !target)
        return -EINVAL;
    ret = mount_path(source, LOOKUP_FOLLOW, &src, &dir);
    return ret == 0 ? bind_dentry(src, dir, target, flags, type) : ret;
}

int vfs_bind_path(const struct path *source, const char *target)
{
    namespace_t ns_held __free(namespace) = namespace_begin();
    int ret = bind_dentry(source->mnt, source->dentry, target, 0, NULL);

    if (ret == 0)
        vfs_mnt_ns_changed();
    return ret;
}

int vfs_bind_mount(const char *source, const char *target, unsigned long flags)
{
    namespace_t ns_held __free(namespace) = namespace_begin();
    int ret = vfs_bind_locked(source, target, flags, NULL);

    if (ret == 0)
        vfs_mnt_ns_changed();
    return ret;
}

int vfs_bind_inode(struct file_system_type *fs, struct inode *inode,
                   const char *target)
{
    namespace_t ns_held __free(namespace) = namespace_begin();
    struct dentry *dentry __free(dput) = NULL;
    struct vfs_mount *on;
    struct vfs_mount *b;
    int ret;

    if (vfs_mnt_ns_loop(inode))
        return -EINVAL;
    ret = mount_path(target, LOOKUP_FOLLOW, &on, &dentry);
    if (ret != 0)
        return ret;
    b = kcalloc(1, sizeof(*b));
    if (!b)
        return -ENOMEM;
    ihold(inode);
    b->mnt_root = d_alloc_root(inode);
    if (!b->mnt_root)
    {
        iput(inode);
        kfree(b);
        return -ENOMEM;
    }
    b->mnt_id = vfs_new_mount_id();
    refcount_set(&b->mnt_count, 0);
    atomic_set(&b->mnt_writers, 0);
    strncpy(b->dev, fs->name, sizeof(b->dev) - 1);
    b->fs = fs;
    b->sb = inode->i_sb;
    b->sb->s_count++;
    b->flags = IR0_MS_BIND;
    ret = mnt_attach(current_mnt_ns(), b, on, dentry);
    if (ret != 0)
    {
        vfs_mount_free(b);
        return ret;
    }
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
    struct dentry *dentry __free(dput) = NULL;
    struct vfs_mount *m;
    unsigned long new_flags;
    atomic_t *hold = NULL;
    int ret;

    if (!path)
        return -EINVAL;
    if (!may_mount())
        return -EPERM;

    ret = mount_path(path, LOOKUP_FOLLOW, &m, &dentry);
    if (ret != 0)
        return ret;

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

/*
 * Linux umount_tree() with UMOUNT_PROPAGATE: @victim, which nothing is on,
 * leaves the caller's table, its copies those of its peers, and each goes once
 * nothing uses it.
 */
static void vfs_detach_mount(struct vfs_mount *victim)
{
    struct vfs_mount *parent = victim->mnt_parent;
    struct dentry *dentry = dget(victim->mnt_mountpoint);

    mnt_remove(current_mnt_ns(), victim);
    propagate_umount(parent, dentry);
    dput(dentry);
}

void detach_mounts(const struct dentry *dentry)
{
    namespace_t ns_held __free(namespace) = namespace_begin();
    struct mnt_namespace *ns;
    struct vfs_mount *m;

    for (ns = mnt_ns_list; ns; ns = ns->next_ns)
    {
        for (m = ns->mounts; m;)
        {
            if (m->mnt_mountpoint != dentry)
            {
                m = m->next;
                continue;
            }
            while (m->mnt_mounts)
                m = m->mnt_mounts;
            mnt_remove(ns, m);
            m = ns->mounts;
        }
    }
}

/*
 * Linux do_umount(): a cwd or a root inside @m, a mount below it or a file
 * in use keeps it busy. Its cached names go first
 * (shrink_dcache_for_umount()); the root of the mount holds one inode. Only
 * the last mount of a filesystem (of any namespace, or a bind) unmounts it.
 */
static int vfs_mount_busy(struct vfs_mount *m)
{
    return refcount_read(&m->mnt_count) > 0 || m->mnt_mounts ||
           !vfs_sb_idle(m);
}

static int vfs_umount_locked(const char *path, int flags)
{
    struct dentry *dentry;
    struct vfs_mount *victim;
    struct vfs_mount *parent;
    struct vfs_mount *m;
    int ret;

    if (!path)
        return -EINVAL;
    if (!may_mount())
        return -EPERM;

    ret = mount_root_path(path,
                          LOOKUP_NO_EXPIRE | ((flags & IR0_UMOUNT_NOFOLLOW)
                                                  ? 0 : LOOKUP_FOLLOW),
                          &victim);
    if (ret != 0)
        return ret;
    if (victim->mnt_locked & MNT_LOCKED)
        return -EINVAL;
    if ((flags & IR0_MNT_FORCE) && !sb_admin(victim->sb))
        return -EPERM;
    /*
     * Linux pivot_root(".", "."): the old root is stacked on /.
     * umount2(".", MNT_DETACH) peels that top mount. A lone root
     * stays busy.
     */
    parent = victim->mnt_parent;
    if (!parent)
        return -EBUSY;

    if (flags & IR0_MNT_DETACH)
    {
        while (victim->mnt_mounts)
        {
            for (m = victim->mnt_mounts; m->mnt_mounts; m = m->mnt_mounts)
                ;
            vfs_detach_mount(m);
        }
        vfs_detach_mount(victim);
        return 0;
    }
    if (vfs_mount_busy(victim))
        return -EBUSY;
    if ((flags & IR0_MNT_EXPIRE) && !victim->mnt_expiry_mark)
    {
        victim->mnt_expiry_mark = 1;
        return -EAGAIN;
    }
    dentry = dget(victim->mnt_mountpoint);
    if (vfs_unhash_idle(victim))
    {
        /* A walk that left it just now can have opened a file: then it waits. */
        vfs_mount_drop(victim);
        propagate_umount(parent, dentry);
    }
    else
    {
        ret = -EBUSY;
    }
    dput(dentry);
    return ret;
}

/*
 * @m goes from where it is to @dentry of @parent (Linux
 * mnt_change_mountpoint()), or becomes the root of the caller's namespace.
 */
static int mnt_move(struct vfs_mount *m, struct vfs_mount *parent,
                    struct dentry *dentry)
{
    unsigned long flags;
    int ret = parent ? d_set_mounted(dentry) : 0;
    struct dentry *old;

    if (ret != 0)
        return ret;
    dget(parent ? dentry : NULL);
    flags = mount_write_lock();
    old = mnt_unhang(m);
    if (parent)
        mnt_hang(m, parent, dentry);
    else
        WRITE_ONCE(current_mnt_ns()->root, m);
    mount_write_unlock(flags);
    mountpoint_put(old);
    return 0;
}

/* @top and all the mounts below it, each after what it is on, into @out. */
static size_t mount_tree(struct vfs_mount *top, struct vfs_mount **out)
{
    struct vfs_mount *m;
    size_t n = 1;
    size_t i;

    out[0] = top;
    for (i = 0; i < n; i++)
        for (m = out[i]->mnt_mounts; m; m = m->mnt_child)
            out[n++] = m;
    return n;
}

int vfs_move_mount(const char *source, const char *target)
{
    namespace_t ns_held __free(namespace) = namespace_begin();
    struct dentry *dentry __free(dput) = NULL;
    struct vfs_mount **tree __free(kfree) = NULL;
    struct vfs_mount *victim;
    struct vfs_mount *parent;
    struct vfs_mount *on;
    struct dentry *old;
    int ret;

    if (!source || !target)
        return -EINVAL;
    if (!may_mount())
        return -EPERM;

    ret = mount_root_path(source, LOOKUP_FOLLOW, &victim);
    if (ret == 0)
        ret = mount_path(target, LOOKUP_FOLLOW, &on, &dentry);
    if (ret != 0)
        return ret;
    parent = victim->mnt_parent;
    if (!parent || (victim->mnt_locked & MNT_LOCKED) ||
        (on == victim && dentry == victim->mnt_root))
        return -EINVAL;
    if (vfs_mnt_under(on, victim))
        return -ELOOP;
    if (S_ISDIR(dentry->d_inode->i_mode) !=
        S_ISDIR(victim->mnt_root->d_inode->i_mode))
        return -ENOTDIR;
    /* Linux do_move_mount(): the mount this one sits on must not be shared. */
    if (parent->mnt_group_id)
        return -EINVAL;

    tree = kmalloc(mount_count() * sizeof(*tree));
    if (!tree)
        return -ENOMEM;
    /* Its old place stays a mountpoint until there is no way back. */
    old = dget(victim->mnt_mountpoint);
    ret = d_set_mounted(old);
    if (ret != 0)
    {
        dput(old);
        return ret;
    }
    ret = mnt_move(victim, on, dentry);
    if (ret == 0)
    {
        ret = propagate_mnt(tree, mount_tree(victim, tree));
        if (ret != 0)
            (void)mnt_move(victim, parent, old);
    }
    mountpoint_put(old);
    if (ret == 0)
        vfs_mnt_ns_changed();
    return ret;
}

int vfs_pivot_root(const char *new_root, const char *put_old)
{
    namespace_t ns_held __free(namespace) = namespace_begin();
    struct dentry *old_dentry __free(dput) = NULL;
    struct dentry *place __free(dput) = NULL;
    struct mnt_namespace *ns = current_mnt_ns();
    struct path old_fs_root;
    struct path new_fs_root;
    struct vfs_mount *new_mnt;
    struct vfs_mount *root;
    struct vfs_mount *on;
    unsigned long flags;
    int ret;

    if (!new_root || !put_old)
        return -EINVAL;
    if (!may_mount())
        return -EPERM;
    root = root_mnt_rcu();
    ret = mount_root_path(new_root, LOOKUP_FOLLOW, &new_mnt);
    if (ret == 0)
        ret = mount_path(put_old, LOOKUP_FOLLOW, &on, &old_dentry);
    if (ret != 0)
        return ret;
    if (!root || new_mnt == root)
        return -EBUSY;
    if (new_mnt->mnt_locked & MNT_LOCKED)
        return -EINVAL;
    if (!S_ISDIR(new_mnt->mnt_root->d_inode->i_mode) ||
        !S_ISDIR(old_dentry->d_inode->i_mode))
        return -ENOTDIR;
    /* pivot_root(2): put_old is at or underneath new_root. */
    if (!vfs_mnt_under(on, new_mnt))
        return -EINVAL;

    old_fs_root.mnt = root;
    old_fs_root.dentry = root->mnt_root;
    /* The new root takes the place of the old one, and that goes on it. */
    place = dget(root->mnt_mountpoint);
    ret = mnt_move(new_mnt, root->mnt_parent, place);
    if (ret == 0)
        ret = mnt_move(root, on, old_dentry);
    if (ret != 0)
        return ret;
    if (on == new_mnt && old_dentry == new_mnt->mnt_root)
    {
        /*
         * systemd mount_switch_root() calls pivot_root(".", ".") after
         * chdir(new_root): the old root is over the new one until umount.
         * Of two on one place, readers of the table take the last.
         */
        struct vfs_mount **link;

        flags = mount_write_lock();
        for (link = &ns->mounts; *link != root; link = &(*link)->next)
            ;
        *link = root->next;
        root->next = ns->mounts;
        ns->mounts = root;
        mount_write_unlock(flags);
    }
    /* Linux path_pivot_root(): tasks on the old root take the new one. */
    new_fs_root.mnt = mntget(new_mnt);
    new_fs_root.dentry = dget(new_mnt->mnt_root);
    chroot_fs_refs(&old_fs_root, &new_fs_root);
    path_put(&new_fs_root);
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
        mnt_remove(ns, m);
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
    c->mnt_parent = NULL;
    c->mnt_mountpoint = NULL;
    c->mnt_mounts = NULL;
    c->mnt_child = NULL;
    c->next = NULL;
    return c;
}

/* The copies of @ns, which nobody sees yet, go. */
static void mnt_ns_discard(struct mnt_namespace *ns)
{
    struct vfs_mount *m;

    while ((m = ns->mounts) != NULL)
    {
        ns->mounts = m->next;
        mnt_discard(m);
    }
}

/*
 * @new has a copy of each mount of @old, in the same order: each goes on the
 * copy of what the other is on.
 */
static int mnt_ns_copy_tree(const struct mnt_namespace *old,
                            struct mnt_namespace *new)
{
    const struct vfs_mount *om;
    const struct vfs_mount *o;
    struct vfs_mount *nm;
    struct vfs_mount *n;
    int ret = 0;

    for (om = old->mounts, nm = new->mounts; om && ret == 0;
         om = om->next, nm = nm->next)
    {
        if (om == old->root)
            new->root = nm;
        for (o = old->mounts, n = new->mounts; o && o != om->mnt_parent;
             o = o->next, n = n->next)
            ;
        if (o)
            ret = mnt_place(nm, n, om->mnt_mountpoint);
    }
    return ret;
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
            mnt_ns_discard(ns);
            namespace_unlock();
            ns_common_free(&ns->ns);
            kfree(ns);
            return -ENOMEM;
        }
        *tail = c;
        tail = &c->next;
    }
    if (mnt_ns_copy_tree(old, ns) != 0)
    {
        mnt_ns_discard(ns);
        namespace_unlock();
        ns_common_free(&ns->ns);
        kfree(ns);
        return -ENOMEM;
    }
    if (user_ns != old->ns.user_ns)
        lock_mnt_tree(ns);
    if (new_fs)
        fs_struct_remap_mounts(new_fs, old->mounts, ns->mounts);
    vfs_drop_mnt_ns_mounts(ns);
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
    unsigned long type = flags & IR0_MS_PROPAGATION;
    struct vfs_mount *top;
    int ret;

    if (!path)
        return -EINVAL;
    if (!may_mount())
        return -EPERM;
    /* Linux flags_to_propagation_type(): exactly one type. */
    if (!type || (type & (type - 1)))
        return -EINVAL;
    /* Linux do_change_type(): only the root of a mount. */
    ret = mount_root_path(path, LOOKUP_FOLLOW, &top);
    if (ret != 0)
        return ret;
    vfs_mount_set_propagation(top, type);
    if (!(flags & IR0_MS_REC))
    {
        vfs_mnt_ns_changed();
        return 0;
    }
    for (struct vfs_mount *m = *mount_head(); m; m = m->next)
    {
        if (m != top && vfs_mnt_under(m, top))
            vfs_mount_set_propagation(m, type);
    }
    vfs_mnt_ns_changed();
    return 0;
}
