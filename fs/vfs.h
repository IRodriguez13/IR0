/* SPDX-License-Identifier: GPL-3.0-only */
/**
 * IR0 Kernel — Core system software
 * Copyright (C) 2025  Iván Rodriguez
 *
 * This file is part of the IR0 Operating System.
 * Distributed under the terms of the GNU General Public License v3.0.
 * See the LICENSE file in the project root for full license information.
 *
 * File: vfs.h
 * Description: IR0 kernel source/header file
 */

/* vfs.h - Minimal path-based Virtual File System */
#pragma once

#include <ir0/stat.h>
#include <ir0/time.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <ir0/rcupdate.h>
#include <ir0/refcount.h>
#include <ir0/types.h>
#include <ir0/vfs_backend.h>
#include <ir0/vfs_file.h>
#include <ir0/statfs.h>
#include <ir0/nsproxy.h>
#include <ir0/wait.h>

struct vfs_dirent;

#define VFS_PATH_MAX IR0_VFS_PATH_MAX
#define VFS_NAME_MAX 255
/* Symlinks one path walk follows, then ELOOP (Linux MAXSYMLINKS). */
#define VFS_MAXSYMLINKS 40

/* file_system_type.fs_flags */
#define FS_REQUIRES_DEV   1 /* the mount source is a block device (Linux) */
#define FS_NOSUID_DEFAULT 2 /* new mounts start MS_NOSUID (pseudo, in-RAM) */
/*
 * Every mount of this type can show the same tree (Linux sysfs): mounting
 * it where it already is succeeds without a second record.
 */
#define FS_SINGLE_INSTANCE 4
/* Names can change behind the VFS: no dentry is kept (super_block SB_NOCACHE). */
#define FS_NO_DCACHE 8
/*
 * It shows the system: a user namespace mounts it only where one that is all
 * visible is mounted already (Linux SB_I_USERNS_VISIBLE).
 */
#define FS_USERNS_VISIBLE 16

struct ir0_swap_extents;

/*
 * Filesystem type descriptor — one per FS driver (Linux file_system_type).
 * @alias:  second type name mount(2) accepts for the same driver, or NULL.
 * @s_op, @i_op, @io_op: its operations (<ir0/vfs_backend.h>), none NULL.
 */
struct super_block;
struct dentry;
struct inode;
struct user_namespace;
/* What mount(2) was given (Linux struct fs_context). */
struct fs_context {
    const char *source;  /* the device, or a name without meaning; or NULL */
    const char *options; /* "a=1,b", or NULL; -EINVAL for one not known */
};

struct file_system_type {
    const char *name;
    const char *alias;
    int fs_flags;
    const struct super_operations *s_op;
    const struct inode_operations *i_op;
    const struct inode_io_operations *io_op;
    /*
     * Read the filesystem @fc names into @sb, new and zeroed: s_fs_info is
     * the filesystem's own, s_root_ino the number of its root directory. On
     * an error kill_sb is called too, as in Linux.
     */
    int (*fill_super)(struct super_block *sb, const struct fs_context *fc);
    /*
     * A single-instance type mounted where it is already: 1 when the mount
     * there, of @sb, is what a new one would be (nothing is mounted), 0
     * for a new mount on top of it (Linux sget()'s test). Without it: 1.
     */
    int (*test_super)(struct super_block *sb);
    /*
     * The last mount of @sb went: write what is pending and free what
     * fill_super kept, which may have got nowhere (s_fs_info NULL).
     */
    void (*kill_sb)(struct super_block *sb);
    /*
     * The user namespace over which mounting it takes CAP_SYS_ADMIN, and
     * which owns the new super_block. Without it the initial one.
     */
    struct user_namespace *(*mount_user_ns)(void);
    /*
     * A type with no tree of its own: mounting it shows this directory of
     * another mount there (Linux's single-instance devpts). Its ops are
     * that mount's.
     */
    const char *view_of;
    struct file_system_type *next;
};

/* vfs_mount.mnt_locked: it stays where it is, stays read-only, no set-uid. */
#define MNT_LOCKED        1u
#define MNT_LOCK_READONLY 2u
#define MNT_LOCK_NOSUID   4u

/* Mount table entry */
struct vfs_mount {
    int mnt_id; /* unique; 1 is above the root, and nobody's */
    struct rcu_head mnt_rcu;
    char dev[64];
    struct file_system_type *fs;
    struct super_block *sb; /* shared by the bind mounts of it */
    /* What the mount shows, a directory or one file, with a reference. */
    struct dentry *mnt_root;
    unsigned long flags; /* MS_RDONLY and friends */
    /*
     * Path references into this mount (struct path: a cwd, a chroot root,
     * a walk in progress): while there is one, umount is EBUSY.
     */
    refcount_t mnt_count;
    atomic_t mnt_writers; /* mnt_want_write(), or MNT_WRITE_HOLD */
    /*
     * Propagation (mount --make-shared and friends): its peer group, the
     * group it is a slave of (0: none) and MS_UNBINDABLE. The mounts of a
     * group, in any namespace, are peers: a mount or umount below one of
     * them happens below the others and below their slaves (fs/pnode.c).
     */
    int mnt_group_id;
    int mnt_master;
    uint8_t mnt_unbindable;
    /* MNT_EXPIRE found it idle; whoever enters it clears this. */
    uint8_t mnt_expiry_mark;
    /* Set while propagate_umount() collects the mounts that go. */
    uint8_t mnt_umount;
    /* What a less privileged mount namespace cannot undo (MNT_LOCK*). */
    uint8_t mnt_locked;
    /*
     * Its place: on @mnt_mountpoint, with a reference, as @mnt_parent shows
     * it. A mount over another is on the root of that one. Both NULL for the
     * root of a namespace and for one that left the tree. What it is called
     * is asked of these when somebody wants to know (mnt_path_prepend()).
     */
    struct vfs_mount *mnt_parent;
    struct dentry *mnt_mountpoint;
    struct vfs_mount *mnt_mounts; /* the first of those on it, newest first */
    struct vfs_mount *mnt_child;  /* the next one of its parent's */
    struct vfs_mount *next;
};

/*
 * Linux struct mnt_namespace: one mount table. clone(2) or unshare(2) with
 * CLONE_NEWNS copies the caller's; each copy shares the filesystems. The
 * namespace_lock() guards the tables and the list of them.
 */
struct mnt_namespace {
    refcount_t count;
    struct ns_common ns;
    struct vfs_mount *mounts; /* newest first */
    struct vfs_mount *root;   /* what the others are on; NULL: none yet */
    struct mnt_namespace *next_ns;
    struct mnt_namespace *next_dead;
    wait_queue_head_t poll; /* Linux mnt_namespace.poll: mountinfo waiters */
    unsigned long event;    /* bumped when the table changes */
};

/* CAP_SYS_ADMIN over the user namespace of the caller's mounts (Linux). */
bool may_mount(void);
/* The caller's mount namespace (init_mnt_ns before the first task). */
struct mnt_namespace *current_mnt_ns(void);
/* @p's, referenced (put_mnt_ns()), or NULL once it exited. */
struct process;
struct mnt_namespace *task_get_mnt_ns(struct process *p);
struct file;
struct poll_table_struct;
/* 1 when @path is /proc/.../mountinfo, mounts or mountstats. */
int vfs_mount_table_file(const char *path);
/* Record the mount-table event this open of a mount file starts from. */
void vfs_mount_file_opened(struct vfs_file *vf);
/* Linux mounts_poll(): POLLPRI|POLLERR once the table changed since the last poll. */
unsigned int vfs_mountinfo_poll(struct file *f, struct vfs_file *vf,
				struct poll_table_struct *pt);

/* Linux mount(2) flag bits we honour today (values match linux/fs.h). */
#define IR0_MS_RDONLY  1
#define IR0_MS_NOSUID  2
#define IR0_MS_REMOUNT 32
#define IR0_MS_BIND    4096
#define IR0_MS_MOVE    8192
#define IR0_MS_REC     16384
#define IR0_MS_SILENT  32768
/* Propagation types (Linux MS_UNBINDABLE .. MS_SHARED). */
#define IR0_MS_UNBINDABLE (1UL << 17)
#define IR0_MS_PRIVATE    (1UL << 18)
#define IR0_MS_SLAVE      (1UL << 19)
#define IR0_MS_SHARED     (1UL << 20)
#define IR0_MS_PROPAGATION \
    (IR0_MS_UNBINDABLE | IR0_MS_PRIVATE | IR0_MS_SLAVE | IR0_MS_SHARED)

/* The mount a file is on, as statx(2) tells it. */
struct stat_mount
{
    int id;   /* mnt_id, 0: on none (a pipe, a socket) */
    int root; /* the file is the root of that mount */
};

/*
 * stat(2) of the global @name in one path walk that checks search permission
 * (Linux vfs_statx()). A last symlink is followed if @follow. @name becomes
 * the resolved name, VFS_PATH_MAX bytes; @mnt may be NULL.
 */
int vfs_statx(char *name, int follow, stat_t *buf, struct stat_mount *mnt);

/* umount2(2) flags (linux/fs.h). */
#define IR0_MNT_FORCE       1 /* no type of IR0 has requests to abort */
#define IR0_MNT_DETACH      2 /* out of the tree now, gone when unused */
#define IR0_MNT_EXPIRE      4 /* only if unused since the last MNT_EXPIRE */
#define IR0_UMOUNT_NOFOLLOW 8 /* the target is no link to follow */

int vfs_remount(const char *path, unsigned long flags);
/* Read-only itself, or its whole filesystem is. */
int vfs_mnt_is_readonly(const struct vfs_mount *m);

/*
 * mount(2) with a propagation type in @flags (Linux do_change_type()): the
 * mount at @path, and with MS_REC every mount below it, becomes shared,
 * private, slave or unbindable. 0, -EINVAL (not a mount, not exactly one
 * type) or -EPERM.
 */
int vfs_change_propagation(const char *path, unsigned long flags);

/*
 * Bind mount (Linux do_loopback()): make @target show the tree that @source
 * names on the filesystem holding it now (same fs, dev and flags, plus
 * IR0_MS_BIND), and with IR0_MS_REC in @flags the mounts below @source but
 * the unbindable ones. Each new mount keeps the peer group and master of
 * the one it copies, and goes to the peers of @target's mount. Unmounting
 * it leaves that filesystem mounted. 0, -EINVAL for an unbindable source,
 * -EBUSY, -ENOMEM or -ENAMETOOLONG.
 */
int vfs_bind_mount(const char *source, const char *target, unsigned long flags);
struct path;
/* The same of a place that was looked up before something covered it. */
int vfs_bind_path(const struct path *source, const char *target);
/*
 * mount(2) MS_MOVE (Linux do_move_mount()): the mount at @source, and the
 * mounts below it, leave that path and appear at @target. systemd's
 * sd-mkdcreds moves the credentials tmpfs from /dev/shm onto
 * /run/credentials/<unit>. 0, -EINVAL, -ELOOP, -ENAMETOOLONG, -ENOMEM
 * or -EPERM.
 */
int vfs_move_mount(const char *source, const char *target);
/*
 * The same for a file no path leads to: @inode, of the unlisted type @fs, on
 * @target. -EINVAL for a mount namespace that
 * is the caller's or older, which could end up holding itself.
 */
int vfs_bind_inode(struct file_system_type *fs, struct inode *inode,
                   const char *target);

/*
 * Directory entry returned by vfs_readdir.
 * @off: optional position cookie (Linux dir_context.pos). A backend that
 *       sets it gives every entry a nonzero value that grows along the
 *       list and does not change when other entries come or go, so a
 *       getdents walk that unlinks what it read still visits every name.
 *       0 means the backend has none and getdents counts entries instead.
 */
struct vfs_dirent {
    char name[VFS_NAME_MAX + 1];
    uint8_t type;
    uint64_t off;
    uint64_t ino; /* st_ino; 0: the backend leaves it to stat */
};

/*
 * d_type values for vfs_dirent (Linux getdents subset, stable ABI).
 */
#define DT_UNKNOWN 0
#define DT_FIFO    1
#define DT_CHR     2
#define DT_DIR     4
#define DT_BLK     6
#define DT_REG     8
#define DT_LNK     10
#define DT_SOCK    12
/* The d_type of a file of mode @mode (Linux S_DT()). */
#define S_DT(mode) (((mode) & S_IFMT) >> 12)

/* Lifecycle */
int vfs_mount(const char *dev, const char *path, const char *fstype,
              const char *data);
/*
 * umount2(2) of the newest mount at @path, with the IR0_MNT_* of @flags.
 * MNT_DETACH takes the mounts below it too.
 */
int vfs_umount(const char *path, int flags);
int vfs_pivot_root(const char *new_root, const char *put_old);
int vfs_init_root(void);

/*
 * The block device a mount source names: a registered block device
 * or a partition of one, with or without its "/dev/".
 */
struct vfs_bdev {
    dev_t dev;  /* for <ir0/buffer.h> and <ir0/blockdev.h> */
    dev_t rdev; /* st_rdev of its node */
};

/*
 * Linux lookup_bdev() for block filesystems: fill @bdev for @source. 0, or
 * -ENOENT (no such path), -ENOTBLK (the path is not a block device),
 * -ENXIO (a block node with no registered device) or -EINVAL (no source).
 */
int lookup_bdev(const char *source, struct vfs_bdev *bdev);

/* Registered filesystem types, in registration order; NULL if none. */
const struct file_system_type *vfs_get_fstypes(void);

/* Mount table (single linked list, newest first); NULL if empty */
struct vfs_mount *vfs_get_mounts(void);

/*
 * Backing store of the page cache (mm/filemap): the inode's file, without
 * permission checks and without the cache itself. vfs_pagecache_lock() is what
 * its filesystem needs around them, before the inode's i_data_sem: nothing
 * where it has its own locks.
 */
struct inode;
void vfs_pagecache_lock(struct inode *inode);
void vfs_pagecache_unlock(struct inode *inode);
int vfs_pagecache_read(struct inode *inode, void *buf, size_t count,
		       off_t offset, size_t *done);
/* All of @count, or -errno. */
int vfs_pagecache_writepage(struct inode *inode, const void *buf, size_t count,
			    off_t offset);
/* inode_io_operations.reserve, for a file system that has it. */
int vfs_pagecache_reserve(struct inode *inode, size_t count, off_t offset,
			  size_t *done);
int vfs_pagecache_size(struct inode *inode, size_t *size);

/* Best-effort sync: flush all registered block devices (FS-level sync later). */
int vfs_sync(void);

/* File operations — @flags must be IR0_O_* (see includes/ir0/open_flags.h) */
/*
 * A regular file or a directory. Symlinks, FIFOs, sockets and devices are
 * the caller's, who looks the name up first: one that became special since
 * is ESTALE, and the caller looks again (Linux do_filp_open()).
 */
int vfs_open(const char *path, int flags, mode_t mode, struct vfs_file **out);
/*
 * open(2) O_TMPFILE (Linux do_tmpfile()): an unnamed regular file with
 * @mode (umask applied) on the filesystem of directory @path, opened with
 * @flags. EOPNOTSUPP where the filesystem has no i_op->tmpfile. Without
 * IR0_O_EXCL in @flags, vfs_link_inode() may give it a name.
 */
int vfs_tmpfile(const char *path, int flags, mode_t mode,
                struct vfs_file **out);
int vfs_read(struct vfs_file *f, char *buf, size_t count);
struct iov_iter;
/*
 * write(2) of @from at *@pos, which moves by what was written; at the end of the
 * file with O_APPEND. The inode is locked. How many bytes, or -errno for none.
 */
int64_t vfs_write_iter(struct vfs_file *f, struct iov_iter *from, off_t *pos);
/*
 * What the page cache can give to @to of a read at @offset, *@done bytes, the
 * position left alone. -EAGAIN: the rest is for vfs_pread(). See filemap_read().
 */
int vfs_read_iter(struct vfs_file *f, struct iov_iter *to, off_t offset,
		  size_t *done);
int vfs_pread(struct vfs_file *f, char *buf, size_t count, off_t offset);
int vfs_pwrite(struct vfs_file *f, const char *buf, size_t count, off_t offset);
int vfs_close(struct vfs_file *f);
/* fstat(2) / ftruncate(2) of an open file: its inode, not its name. */
int vfs_fstat(struct vfs_file *f, stat_t *st);
int vfs_ftruncate(struct vfs_file *f, size_t length);
/* fallocate(2) of an open file: its inode's, -EOPNOTSUPP without one. */
int vfs_fallocate(struct vfs_file *f, int mode, uint64_t offset, uint64_t len);
off_t vfs_lseek(struct vfs_file *f, off_t offset, int whence);

/* Path operations */
int vfs_stat(const char *path, stat_t *buf);
/*
 * Kernel getxattr without the syscall permission check. Used by
 * inode_permission() for system.posix_acl_access. -ENODATA when missing.
 */
ssize_t vfs_getxattr_kernel(const char *path, const char *name, void *value,
			    size_t size);
/*
 * Resolve every symlink in the absolute @path (@size bytes), the last
 * component's included, the way the path walk does: their targets are
 * walked from the directory holding each link, ".." physically. A
 * missing last component keeps its name. ELOOP after VFS_MAXSYMLINKS;
 * other lookup errors leave @path as is for the operation to report.
 */
int vfs_follow_symlinks(char *path, size_t size);
/*
 * @path with every directory resolved (symlinks, "..", mounts) and the
 * last component kept as is; @path itself when the walk fails, so the
 * caller reports the error the way it always has. -ENAMETOOLONG when the
 * name does not fit @out_sz, else 0.
 */
int vfs_resolve_dirs(const char *path, char *out, size_t out_sz);


/*
 * Linux may_lookup(): search permission on every directory before the
 * final component. Missing is ENOENT, a non-directory is ENOTDIR, and a
 * directory without search is EACCES. Call before the final name is
 * looked up, so a denied search is not reported as ENOENT.
 */
int vfs_check_dir_traverse(const char *path);
struct ir0_statfs;
int vfs_mkdir(const char *path, int mode);
int vfs_unlink(const char *path);
int vfs_rmdir(const char *path);
/*
 * /proc/sys/fs/protected_hardlinks: with 1, only the owner of a file links it,
 * or who may read and write it when it is a plain one. As Linux, 0 at boot.
 */
extern int sysctl_protected_hardlinks;
int vfs_link(const char *oldpath, const char *newpath);
/*
 * Linux vfs_link() for the inode of an open file (linkat(2) with
 * AT_EMPTY_PATH or through /proc/<pid>/fd/<n>): the name @newpath for
 * @inode. A file with no name left is ENOENT unless it is a linkable
 * O_TMPFILE file; EPERM when the filesystem cannot (no i_op->link).
 */
int vfs_link_inode(struct inode *inode, const char *newpath);
int vfs_rename(const char *oldpath, const char *newpath);
int vfs_symlink(const char *target, const char *linkpath);
/*
 * mknod(2) of a regular file, FIFO, socket or device node @path: @mode
 * holds the type and the permissions, the umask already applied. EEXIST,
 * EROFS, EACCES when the directory may not be written, or EPERM when the
 * filesystem stores no such node.
 */
int vfs_mknod(const char *path, mode_t mode, dev_t rdev);
/*
 * The inode @path names, its last symlink not followed, with a reference
 * (iput() it): 0 and *@out NULL when the path is on a filesystem without
 * inodes (proc, sys, dev), or the walk's error.
 */
struct inode;
int vfs_lookup_inode(const char *path, struct inode **out);
/*
 * The kernel's own nodes (Linux fs/init.c init_mknod()/init_unlink(),
 * used by devtmpfs): no permission check and no umask. vfs_kern_mknod()
 * makes the directory (S_IFDIR in @mode) or special file @path, or keeps
 * the one there when it has the same type and device number, and gives
 * it @mode's permissions and @uid/@gid; EEXIST for another file there.
 */
int vfs_kern_mknod(const char *path, mode_t mode, dev_t rdev, uid_t uid,
                   gid_t gid);
int vfs_kern_unlink(const char *path);
/* The kernel's own symlink @path -> @target (Linux init_symlink()); EEXIST. */
int vfs_kern_symlink(const char *target, const char *path);
int vfs_readlink(const char *path, char *buf, size_t buflen);
int vfs_readdir(const char *path, struct vfs_dirent *entries, int max);
/*
 * The same of the open directory @f, whatever its name is by now (Linux
 * iterate_dir()): open(2) asked for the permission. -ENOENT once removed.
 */
int vfs_iterate_dir(struct vfs_file *f, struct vfs_dirent *entries, int max);
int vfs_chown(const char *path, uid_t owner, gid_t group);
int vfs_chmod(const char *path, mode_t mode);
/*
 * fchown(2)/fchmod(2) of open file @f: its inode when the backend changes
 * attributes by inode (a file with no name included), else its path.
 */
int vfs_fchown(struct vfs_file *f, uid_t owner, gid_t group);
int vfs_fchmod(struct vfs_file *f, mode_t mode);
int vfs_truncate(const char *path, size_t length);
int vfs_utimens(const char *path, const struct timespec times[2]);
/*
 * swapon(2): the disk of the file @path, a name with no symlinks, and where
 * its pages are on it. -EINVAL when its filesystem has no swap files. The
 * caller frees @out after success.
 */
int vfs_map_swap_extents(const char *path, struct ir0_swap_extents *out,
			 dev_t *dev);

/*
 * Linux inode_permission() after the lookup: may @cred access the file
 * @path names (its last symlink not followed) for @access (ACCESS_*
 * bits; 0 only checks that it exists)? 0, -EACCES or the lookup error.
 */
struct ir0_task_cred;
int vfs_permission(const char *path, int access,
                   const struct ir0_task_cred *cred);


/*
 * Open the program @path for execve(2) (Linux do_open_execat()): a regular
 * file the caller may execute, else -EACCES. What it names is settled here,
 * once; (*out)->path is the file itself, no symlink. Until vfs_close() nobody
 * opens the file to write; -ETXTBSY when someone has.
 */
int vfs_open_exec(const char *path, struct vfs_file **out);
/* @f no longer keeps others from writing its file (or from running it). */
void vfs_allow_write(struct vfs_file *f);

/* May a program on @m (NULL: on none) raise privileges on exec? */
bool mnt_may_suid(const struct vfs_mount *m);
