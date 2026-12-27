/* SPDX-License-Identifier: GPL-3.0-only */
/**
 * IR0 Kernel — Core system software
 * Copyright (C) 2026  Iván Rodriguez
 *
 * File: vfs_backend.h
 * Description: VFS ↔ filesystem backend contract (see docs/fs-vfs-contract.md).
 */

#pragma once

#include <stdbool.h>
#include <ir0/stat.h>
#include <ir0/swap.h>
#include <ir0/time.h>
#include <stddef.h>
#include <stdint.h>
#include <ir0/types.h>

/* Linux struct iattr: which attributes a setattr changes (ia_valid). */
#define ATTR_MODE 0x1u
#define ATTR_UID 0x2u
#define ATTR_GID 0x4u

struct vfs_dirent;
struct inode;

struct iattr {
	unsigned int ia_valid;
	mode_t ia_mode;		/* permission bits; the file type stays */
	uid_t ia_uid;
	gid_t ia_gid;
};

/*
 * Operations on a file named by its inode number (Linux inode_operations
 * and file_operations of a regular file), for a backend that can address
 * its files that way. They are what an open file uses, so a file keeps
 * working after it lost its names. The inode names the mount (i_sb, whose
 * s_fs_info is the backend's state), the file (i_ino) and the backend's
 * per-file state (i_private). Same conventions as the path operations
 * below. @lookup (Linux inode_operations.lookup) fills @st for the entry
 * @name of directory @dir, a single component, never "." or "..":
 * -ENOENT when there is none, -ENOTDIR when @dir is not a directory;
 * st_ino names the inode. @stat works on every inode @lookup returns,
 * directories included. @open_inode (optional) fills i_private for the
 * file at backend @path when the inode is created; @release (optional)
 * frees it when the inode goes. @evict frees a file whose link count is 0
 * when the VFS drops its last reference (see inode_orphan() in
 * <ir0/inode.h>).
 *
 * @tmpfile (optional, Linux inode_operations.tmpfile) makes a regular
 * file with no name and link count 0 on the filesystem of directory
 * @dir, with @mode (S_IFREG and the permission bits, umask applied),
 * owned by the caller, and fills @st; @evict frees it after its last
 * reference unless @link named it. NULL: O_TMPFILE is EOPNOTSUPP there.
 * @link (optional, Linux inode_operations.link) gives @inode the new
 * name @name, which the VFS has checked is free, in directory @dir of
 * the same filesystem: what linkat(2) of an open file uses.
 * @setattr (optional, Linux inode_operations.setattr) changes what
 * @ia->ia_valid names and the change time, the caller having checked the
 * permission: what fchmod(2) and fchown(2) of an open file use, named or
 * not. NULL: they go through the path operations.
 * @open_fd (optional, Linux file_operations.open that brings its own f_op)
 * gives open(2) its descriptor, for a file whose open files are objects of
 * the filesystem (nsfs); the VFS checked the permission. Not under the
 * fs-op lock.
 *
 * Directory and name operations are the same contract, addressed by the
 * directory inode and one name, never by a path string. The VFS walks the
 * name once and calls these; a NULL hook falls back to the path operation
 * of the same name, for a filesystem that has not moved yet. @readdir
 * lists @dir (not a directory: -ENOTDIR). @create, @mkdir, @unlink, @rmdir,
 * @symlink and @mknod change directory @dir; the VFS has checked that the
 * name is free or that the caller may remove it. @rename moves @old_name
 * of @old_dir to @new_name of @new_dir of the same filesystem; the VFS
 * has already removed an existing target. @readlink fills @buf for the
 * symlink @inode.
 */
struct vfs_inode_ops {
	int (*lookup)(struct inode *dir, const char *name, stat_t *st);
	int (*open_inode)(struct inode *inode, const char *path);
	int (*stat)(struct inode *inode, stat_t *buf);
	int (*read)(struct inode *inode, void *buf, size_t count,
		    size_t *bytes_read, off_t offset);
	int (*write)(struct inode *inode, const void *buf, size_t count,
		     size_t *bytes_written, off_t offset);
	int (*truncate)(struct inode *inode, size_t length);
	/*
	 * fallocate(2) (Linux file_operations.fallocate), checked already:
	 * FALLOC_FL_* @mode, @len > 0. Without it fallocate is EOPNOTSUPP.
	 */
	int (*fallocate)(struct inode *inode, int mode, uint64_t offset,
			 uint64_t len);
	void (*evict)(struct inode *inode);
	void (*release)(struct inode *inode);
	int (*tmpfile)(struct inode *dir, mode_t mode, stat_t *st);
	int (*link)(struct inode *inode, struct inode *dir, const char *name);
	int (*setattr)(struct inode *inode, const struct iattr *ia);
	int (*open_fd)(struct inode *inode, int flags);
	int (*readdir)(struct inode *dir, struct vfs_dirent *entries, int max);
	int (*create)(struct inode *dir, const char *name, mode_t mode);
	int (*mkdir)(struct inode *dir, const char *name, mode_t mode);
	int (*unlink)(struct inode *dir, const char *name);
	int (*rmdir)(struct inode *dir, const char *name);
	int (*rename)(struct inode *old_dir, const char *old_name,
		      struct inode *new_dir, const char *new_name);
	int (*symlink)(struct inode *dir, const char *name, const char *target);
	int (*readlink)(struct inode *inode, char *buf, size_t buflen);
	int (*mknod)(struct inode *dir, const char *name, mode_t mode,
		     dev_t rdev);
};

/*
 * Inode operations for a filesystem whose files are named, not numbered
 * (proc, sysfs, heart): lookup and stat go through vfs_ops.stat on the
 * backend path, which reports st_ino 0, so every lookup makes a fresh,
 * uncached inode (fs/inode.c).
 */
extern const struct vfs_inode_ops simple_name_iops;

/*
 * Every block/filesystem driver registers a struct vfs_ops table.
 * VFS dispatches path-based operations; backends must not depend on
 * syscalls, process state, or workload-specific harness code.
 *
 * Return convention: 0 on success, negative errno on failure.
 * Partial I/O: on success, *bytes_* out-parameters hold bytes transferred
 * (may be less than count at EOF). Return value of vfs_read/vfs_write is
 * the byte count; backend read/write return 0 and set *bytes_*.
 */

struct vfs_ops {
	/*
	 * @read takes the locks it needs: it reports what others own, the
	 * mappings of a process for one, whose mmap_lock comes before the
	 * lock the VFS holds over the other calls.
	 */
	bool unlocked_read;
	int (*stat)(const char *path, stat_t *buf);
	int (*mkdir)(const char *path, mode_t mode);
	int (*create)(const char *path, mode_t mode);
	int (*unlink)(const char *path);
	int (*rmdir)(const char *path);
	int (*link)(const char *oldpath, const char *newpath);
	/*
	 * Atomic rename within the same mount when the backend supports it
	 * (e.g. 9P TRENAMEAT). If NULL, vfs_rename falls back to link+unlink.
	 */
	int (*rename)(const char *oldpath, const char *newpath);
	/*
	 * Make the FIFO, socket or character or block device @path (Linux
	 * inode_operations.mknod): @mode holds the type and the permission
	 * bits, the umask already applied; @rdev is the device number. NULL
	 * when the filesystem cannot store special files: mknod(2) is EPERM.
	 */
	int (*mknod)(const char *path, mode_t mode, dev_t rdev);
	/* NULL when the filesystem stores no symlinks: symlink(2) is EPERM. */
	int (*symlink)(const char *target, const char *linkpath);
	/*
	 * Copy symlink target into @buf (NUL-terminated). Return bytes that
	 * would be needed excluding NUL (POSIX readlink style), or -errno.
	 */
	int (*readlink)(const char *path, char *buf, size_t buflen);
	int (*chown)(const char *path, uid_t owner, gid_t group);
	int (*chmod)(const char *path, mode_t mode);
	int (*readdir)(const char *path, struct vfs_dirent *entries, int max);
	/*
	 * Optional open(2) check, called by vfs_open() after the permission
	 * checks with the IR0_O_* flags; a negative errno fails the open.
	 */
	int (*open)(const char *path, int flags);
	/*
	 * Offset-aware read (POSIX pread semantics at backend level).
	 * offset >= file size: *bytes_read = 0, return 0 (EOF).
	 * offset < 0: -EINVAL.
	 * Directory: -EISDIR. Missing path: -ENOENT.
	 */
	int (*read)(const char *path, void *buf, size_t count,
		    size_t *bytes_read, off_t offset);
	/*
	 * Offset-aware write (POSIX pwrite semantics at backend level).
	 * May extend file if offset + count > st_size (sparse hole fill with
	 * zero bytes between old size and offset is backend-defined; tmpfs
	 * zero-fills, MINIX writes zero blocks).
	 * offset < 0: -EINVAL.
	 */
	int (*write)(const char *path, const void *buf, size_t count,
		     size_t *bytes_written, off_t offset);
	/*
	 * Truncate regular file to length bytes. length <= current size.
	 * Growing truncate: -ENOSYS unless backend supports it.
	 * Directory: -EISDIR. length > max file size: -EFBIG.
	 */
	int (*truncate)(const char *path, size_t length);
	/*
	 * utimensat(2) backend: set access/modification times.
	 * times == NULL means "now" for both. Backends with a single on-disk
	 * timestamp (MINIX v1) store the modification time and report it for
	 * both st_atim and st_mtim.
	 */
	int (*utimens)(const char *path, const struct timespec times[2]);
	/*
	 * swapon(2) of a file: its disk, and where on it the blocks of the file
	 * are, with ir0_swap_extents_build(). NULL: no file is a swap area.
	 */
	int (*map_swap_extents)(const char *path, struct ir0_swap_extents *out,
				dev_t *dev);
	/*
	 * Extended attributes (Linux inode xattr handlers). NULL: the
	 * syscalls return EOPNOTSUPP on this filesystem.
	 */
	int (*setxattr)(const char *path, const char *name, const void *value,
			size_t size, int flags);
	ssize_t (*getxattr)(const char *path, const char *name, void *value,
			    size_t size);
	ssize_t (*listxattr)(const char *path, char *list, size_t size);
	int (*removexattr)(const char *path, const char *name);
	/* Inode-addressed operations, or NULL (files are named by path). */
	const struct vfs_inode_ops *iops;
};

/*
 * VFS path helpers (implemented in fs/vfs*.c) — syscalls must use these,
 * never backend-specific minix_* or fat_* symbols.
 *
 * vfs_pread / vfs_pwrite: explicit offset; does not advance vfs_file->pos.
 * vfs_truncate(path, length): permission-checked truncate.
 * vfs_stat: delegates to ops->stat; metadata must reflect on-disk/in-memory
 * state after truncate and close (no stale inode cache).
 * vfs_rename: link + unlink composition when ops->link is present.
 * vfs_readdir: maps to getdents-style directory listing (DT_DIR/DT_REG).
 */
