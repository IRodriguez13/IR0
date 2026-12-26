/* SPDX-License-Identifier: GPL-3.0-only */
/**
 * IR0 Kernel — Core system software
 * Copyright (C) 2026  Iván Rodriguez
 *
 * File: meta_sys.c
 * Description: stat, chmod/chown, link, rename and flock syscalls.
 */

#include "fs_syscalls_internal.h"
#include <ir0/file.h>
#include <ir0/inode.h>
#include <ir0/shmem.h>

/* fs_resolve_fchmodat_path(): the call acts on its dirfd (> 0, not errno). */
#define FCHMODAT_ON_FD 1

static int64_t do_readlinkat(int dirfd, const char *pathname, char *buf,
                             size_t bufsiz)
{
  char *resolved __free(kfree) = kmalloc(VFS_PATH_MAX);
  if (!resolved)
    return -ENOMEM;
  char *kbuf __free(kfree) = kmalloc(VFS_PATH_MAX);
  if (!kbuf)
    return -ENOMEM;
  stat_t st;
  size_t len;
  size_t copy_len;
  bool empty;
  char first;
  int rc;

  if (!process_get_current() || !pathname || !buf)
    return -EFAULT;
  if (bufsiz == 0)
    return -EINVAL;

  /*
   * Linux do_readlinkat(): an empty name is @dirfd itself, a symlink an
   * O_PATH | O_NOFOLLOW open named; anything else there is ENOENT.
   */
  if (copy_from_user(&first, pathname, sizeof(first)) != 0)
    return -EFAULT;
  empty = first == '\0';
  if (empty && dirfd == IR0_AT_FDCWD)
    return -ENOENT;
  if (empty)
    rc = fs_resolve_at_empty(dirfd, resolved, VFS_PATH_MAX);
  else
    rc = ir0_resolve_path_at(dirfd, pathname, resolved, VFS_PATH_MAX);
  if (rc != 0)
    return rc;

  rc = vfs_readlink(resolved, kbuf, VFS_PATH_MAX);
  if (empty && (rc == -EINVAL || rc == -ENOSYS))
    return -ENOENT;
  if (rc >= 0)
  {
    len = (size_t)rc;
    copy_len = len;
    if (copy_len > bufsiz)
      copy_len = bufsiz;
    if (copy_to_user(buf, kbuf, copy_len) != 0)
      return -EFAULT;
    return (int64_t)copy_len;
  }
  if (rc != -ENOSYS)
    return rc;
  /* A filesystem without readlink has no symlinks. */
  return vfs_stat(resolved, &st) == 0 ? -EINVAL : -ENOENT;
}

static int64_t do_symlinkat(const char *target, int linkdirfd,
                            const char *linkpath)
{
  char *link_resolved __free(kfree) = kmalloc(VFS_PATH_MAX);
  if (!link_resolved)
    return -ENOMEM;
  char *target_copy __free(kfree) = kmalloc(VFS_PATH_MAX);
  if (!target_copy)
    return -ENOMEM;
  stat_t st;
  long len;
  int rc;

  if (!process_get_current() || !target || !linkpath)
    return -EFAULT;
  len = copy_path_from_user(target_copy, target, IR0_PATH_MAX);
  if (len < 0)
    return (int)len;

  rc = ir0_resolve_path_at(linkdirfd, linkpath, link_resolved,
                           VFS_PATH_MAX);
  if (rc != 0)
    return rc;

  if (vfs_stat(link_resolved, &st) == 0)
    return -EEXIST;
  return vfs_symlink(target_copy, link_resolved);
}

/* fstat(2) into a kernel stat_t. */
int file_getattr(struct file *f, stat_t *kst_out)
{
  stat_t kst;
  int rc;

  if (f->op->getattr)
  {
    rc = f->op->getattr(f, &kst);
    if (rc != 0)
      return rc;
  }
  else if (file_vfs(f))
  {
    /* An open file answers for its inode, named or not (Linux vfs_fstat). */
    rc = vfs_fstat(file_vfs(f), &kst);
    if (rc != 0)
      return rc;
  }
  else if (file_path(f)[0] == '\0')
  {
    /* Linux anon_inode_mkinode(): one inode, 0600, no file type. */
    memset(&kst, 0, sizeof(kst));
    kst.st_mode = S_IRUSR | S_IWUSR;
    kst.st_nlink = 1;
    kst.st_ino = ANON_INODE_INO;
    kst.st_blksize = PAGE_SIZE_4KB;
  }
  else
  {
    rc = vfs_stat(file_path(f), &kst);
    if (rc != 0 && f->dev_node)
    {
      /* The boot console before /dev exists, or a device that left. */
      memset(&kst, 0, sizeof(kst));
      kst.st_mode = S_IFCHR | (f->dev_node->entry.mode & 07777);
      kst.st_rdev = f->dev_node->entry.rdev;
      kst.st_nlink = 1;
      rc = 0;
    }
    if (rc != 0)
      return rc;
  }

  *kst_out = kst;
  return 0;
}

/* The mount a file is on, as statx(2) tells it. */
struct stat_mount
{
  int id;   /* mnt_id, 0: on none (a pipe, a socket) */
  int root; /* the file is the root of that mount */
};

/* @mnt may be NULL, here and in fs_fstatat_kernel(). */
static int64_t fs_fstat_kernel(int fd, stat_t *kst_out, struct stat_mount *mnt)
{
  struct file *f __free(fput) = fget(fd);

  if (!f)
    return -EBADF;
  if (mnt && file_path(f)[0] == '/')
    mnt->id = vfs_path_mount_id(file_path(f), &mnt->root);
  return file_getattr(f, kst_out);
}

int64_t sys_fstat(int fd, stat_t *buf)
{
  stat_t kst;
  int64_t rc;

  rc = fs_fstat_kernel(fd, &kst, NULL);
  if (rc != 0)
    return rc;
  if (ir0_copy_stat_to_user(buf, &kst) != 0)
    return -EFAULT;
  return 0;
}

/* lstat(2) (x86_64): fstatat(AT_FDCWD, path, buf, AT_SYMLINK_NOFOLLOW). */
int64_t sys_lstat(const char *pathname, stat_t *buf)
{
  return sys_newfstatat(IR0_AT_FDCWD, pathname, buf, IR0_AT_SYMLINK_NOFOLLOW);
}

int64_t sys_stat(const char *pathname, stat_t *buf)
{
  char *resolved __free(kfree) = kmalloc(VFS_PATH_MAX);
  if (!resolved)
    return -ENOMEM;
  stat_t kst;
  int64_t rc;

  if (!process_get_current() || !pathname || !buf)
    return -EFAULT;

  memset(&kst, 0, sizeof(kst));
  rc = ir0_resolve_user_path(pathname, resolved, VFS_PATH_MAX);
  if (rc != 0)
    return rc;

  rc = proc_ns_link_stat(resolved, &kst);
  if (rc == 1)
  {
    rc = vfs_follow_symlinks(resolved, VFS_PATH_MAX);
    if (rc == 0)
      rc = vfs_stat(resolved, &kst);
  }

  if (rc != 0)
    return rc;
  if (ir0_copy_stat_to_user(buf, &kst) != 0)
    return -EFAULT;
  return 0;
}

/*
 * fstatat(2) into a kernel stat_t: AT_EMPTY_PATH with "" describes dirfd
 * itself (Linux vfs_fstatat()), AT_SYMLINK_NOFOLLOW the link itself.
 */
static int64_t fs_fstatat_kernel(int dirfd, const char *pathname, int flags,
                                 stat_t *kst, struct stat_mount *mnt)
{
  char *resolved __free(kfree) = kmalloc(VFS_PATH_MAX);
  if (!resolved)
    return -ENOMEM;
  int64_t rc;
  char first;

  if (!process_get_current())
    return -ESRCH;

  memset(kst, 0, sizeof(*kst));
  if ((flags & IR0_AT_EMPTY_PATH) &&
      copy_from_user(&first, pathname, sizeof(first)) == 0 && first == '\0')
  {
    if (dirfd != IR0_AT_FDCWD)
      return fs_fstat_kernel(dirfd, kst, mnt);
    rc = fs_resolve_at_empty(dirfd, resolved, VFS_PATH_MAX);
  }
  else
  {
    rc = ir0_resolve_path_at(dirfd, pathname, resolved, VFS_PATH_MAX);
  }
  if (rc != 0)
    return rc;
  if (!(flags & IR0_AT_SYMLINK_NOFOLLOW))
  {
    /* A magic link: what it names is no path. */
    rc = proc_ns_link_stat(resolved, kst);
    if (rc != 1)
      return rc;
    rc = vfs_follow_symlinks(resolved, VFS_PATH_MAX);
    if (rc != 0)
      return rc;
  }

  if (mnt)
    mnt->id = vfs_path_mount_id(resolved, &mnt->root);
  return vfs_stat(resolved, kst);
}

/*
 * sys_newfstatat - Linux newfstatat(2) subset.
 */
int64_t sys_newfstatat(int dirfd, const char *pathname, stat_t *buf, int flags)
{
  stat_t kst;
  int64_t rc;

  rc = fs_fstatat_kernel(dirfd, pathname, flags, &kst, NULL);
  if (rc != 0)
    return rc;
  if (ir0_copy_stat_to_user(buf, &kst) != 0)
    return -EFAULT;
  return 0;
}

/* Linux struct statx (include/uapi/linux/stat.h), 256 bytes. */
struct statx_timestamp_user
{
  int64_t tv_sec;
  uint32_t tv_nsec;
  int32_t reserved;
};

struct statx_user
{
  uint32_t stx_mask;
  uint32_t stx_blksize;
  uint64_t stx_attributes;
  uint32_t stx_nlink;
  uint32_t stx_uid;
  uint32_t stx_gid;
  uint16_t stx_mode;
  uint16_t spare0;
  uint64_t stx_ino;
  uint64_t stx_size;
  uint64_t stx_blocks;
  uint64_t stx_attributes_mask;
  struct statx_timestamp_user stx_atime;
  struct statx_timestamp_user stx_btime;
  struct statx_timestamp_user stx_ctime;
  struct statx_timestamp_user stx_mtime;
  uint32_t stx_rdev_major;
  uint32_t stx_rdev_minor;
  uint32_t stx_dev_major;
  uint32_t stx_dev_minor;
  uint64_t stx_mnt_id;
  uint64_t spare2[13];
};

_Static_assert(sizeof(struct statx_user) == 256, "struct statx is 256 bytes");

#define STATX_BASIC_STATS 0x7ffU
#define STATX_MNT_ID 0x1000U
#define STATX_ATTR_MOUNT_ROOT 0x2000ULL
#define STATX_RESERVED 0x80000000U
#define STATX_AT_NO_AUTOMOUNT 0x800
#define STATX_AT_SYNC_TYPE 0x6000

/* Linux new_decode_dev(): the major/minor halves of a dev_t. */
static uint32_t statx_dev_major(uint64_t dev)
{
  return (uint32_t)((dev >> 8) & 0xfffU);
}

static uint32_t statx_dev_minor(uint64_t dev)
{
  return (uint32_t)((dev & 0xffU) | ((dev >> 12) & 0xfff00U));
}

/*
 * sys_statx - statx(2): the fstatat() lookup, reported in struct statx.
 * Every basic field is filled whatever @mask asks (Linux may return more
 * than requested); birth time is not available.
 */
int64_t sys_statx(int dirfd, const char *pathname, int flags,
                  unsigned int mask, void *buf)
{
  struct stat_mount mnt = { 0, 0 };
  struct statx_user sx;
  stat_t kst;
  int64_t rc;

  if (flags & ~(IR0_AT_SYMLINK_NOFOLLOW | STATX_AT_NO_AUTOMOUNT |
                IR0_AT_EMPTY_PATH | STATX_AT_SYNC_TYPE))
    return -EINVAL;
  if ((flags & STATX_AT_SYNC_TYPE) == STATX_AT_SYNC_TYPE)
    return -EINVAL;
  if (mask & STATX_RESERVED)
    return -EINVAL;

  rc = fs_fstatat_kernel(dirfd, pathname, flags, &kst, &mnt);
  if (rc != 0)
    return rc;

  memset(&sx, 0, sizeof(sx));
  sx.stx_mask = STATX_BASIC_STATS;
  sx.stx_blksize = (uint32_t)kst.st_blksize;
  sx.stx_nlink = (uint32_t)kst.st_nlink;
  sx.stx_uid = (uint32_t)kst.st_uid;
  sx.stx_gid = (uint32_t)kst.st_gid;
  sx.stx_mode = (uint16_t)kst.st_mode;
  sx.stx_ino = (uint64_t)kst.st_ino;
  sx.stx_size = (uint64_t)kst.st_size;
  sx.stx_blocks = (uint64_t)kst.st_blocks;
  sx.stx_atime.tv_sec = (int64_t)kst.st_atime;
  sx.stx_ctime.tv_sec = (int64_t)kst.st_ctime;
  sx.stx_mtime.tv_sec = (int64_t)kst.st_mtime;
  sx.stx_rdev_major = statx_dev_major((uint64_t)kst.st_rdev);
  sx.stx_rdev_minor = statx_dev_minor((uint64_t)kst.st_rdev);
  sx.stx_dev_major = statx_dev_major((uint64_t)kst.st_dev);
  sx.stx_dev_minor = statx_dev_minor((uint64_t)kst.st_dev);
  sx.stx_attributes_mask = STATX_ATTR_MOUNT_ROOT;
  if (mnt.id)
  {
    sx.stx_mask |= STATX_MNT_ID;
    sx.stx_mnt_id = (uint64_t)mnt.id;
    if (mnt.root)
      sx.stx_attributes |= STATX_ATTR_MOUNT_ROOT;
  }
  if (copy_to_user(buf, &sx, sizeof(sx)) != 0)
    return -EFAULT;
  return 0;
}

int64_t sys_unlinkat(int dirfd, const char *pathname, int flags)
{
  char *resolved __free(kfree) = kmalloc(VFS_PATH_MAX);
  if (!resolved)
    return -ENOMEM;
  int rc;

  if (!process_get_current() || !pathname)
    return -EFAULT;
  if (flags & ~AT_REMOVEDIR)
    return -EINVAL;

  rc = ir0_resolve_path_at(dirfd, pathname, resolved, VFS_PATH_MAX);
  if (rc != 0)
    return rc;

  /* rmdir(2): only an empty directory goes; never the tree under it. */
  if (flags & AT_REMOVEDIR)
    return vfs_rmdir(resolved);

  /* unlink(2) of a directory is EISDIR; only rmdir removes one. */
  return vfs_unlink(resolved);
}

int64_t sys_renameat(int olddirfd, const char *oldpath,
                     int newdirfd, const char *newpath)
{
  char *old_resolved __free(kfree) = kmalloc(VFS_PATH_MAX);
  if (!old_resolved)
    return -ENOMEM;
  char *new_resolved __free(kfree) = kmalloc(VFS_PATH_MAX);
  if (!new_resolved)
    return -ENOMEM;
  int rc;

  if (!process_get_current() || !oldpath || !newpath)
    return -EFAULT;

  rc = ir0_resolve_path_at(olddirfd, oldpath, old_resolved, VFS_PATH_MAX);
  if (rc != 0)
    return rc;
  rc = ir0_resolve_path_at(newdirfd, newpath, new_resolved, VFS_PATH_MAX);
  if (rc != 0)
    return rc;

  return vfs_rename(old_resolved, new_resolved);
}

int64_t sys_readlink(const char *pathname, char *buf, size_t bufsiz)
{
  return do_readlinkat(IR0_AT_FDCWD, pathname, buf, bufsiz);
}

int64_t sys_readlinkat(int dirfd, const char *pathname, char *buf, size_t bufsiz)
{
  return do_readlinkat(dirfd, pathname, buf, bufsiz);
}

int64_t sys_symlink(const char *target, const char *linkpath)
{
  return do_symlinkat(target, IR0_AT_FDCWD, linkpath);
}

int64_t sys_symlinkat(const char *target, int dirfd, const char *linkpath)
{
  return do_symlinkat(target, dirfd, linkpath);
}

/*
 * The file fchmodat2(2)/fchownat(2) act on, as a path in @resolved; or
 * FCHMODAT_ON_FD when it is @dirfd itself (an empty path, AT_EMPTY_PATH),
 * which may have no name left.
 */
static int fs_resolve_fchmodat_path(int dirfd, const char *pathname, char *resolved,
                                  size_t resolved_sz, int flags)
{
  char *path_copy __free(kfree) = kmalloc(VFS_PATH_MAX);
  if (!path_copy)
    return -ENOMEM;
  long len;
  int rc;

  if (!pathname)
    return -EFAULT;
  if (flags & ~(IR0_AT_SYMLINK_NOFOLLOW | IR0_AT_EMPTY_PATH))
    return -EINVAL;
  len = copy_path_from_user(path_copy, pathname, IR0_PATH_MAX);
  if (len < 0)
    return (int)len;

  if (path_copy[0] == '\0')
  {
    if (!(flags & IR0_AT_EMPTY_PATH))
      return -ENOENT;
    if (dirfd != IR0_AT_FDCWD)
      return FCHMODAT_ON_FD;
    return fs_resolve_at_empty(dirfd, resolved, resolved_sz);
  }

  rc = ir0_resolve_path_at(dirfd, pathname, resolved, resolved_sz);
  /* Linux: the last symlink is followed unless AT_SYMLINK_NOFOLLOW. */
  if (rc == 0 && !(flags & IR0_AT_SYMLINK_NOFOLLOW))
    rc = vfs_follow_symlinks(resolved, resolved_sz);
  return rc;
}

/* fchmod(2) of @fd: through its open file, which may have no name. */
static int64_t fd_chmod(int fd, mode_t mode)
{
  struct file *f __free(fput) = fget(fd);
  char *resolved __free(kfree) = NULL;
  int rc;

  if (!f)
    return -EBADF;
  if (file_vfs(f))
    return vfs_fchmod(file_vfs(f), mode);
  resolved = kmalloc(VFS_PATH_MAX);
  if (!resolved)
    return -ENOMEM;
  rc = fs_resolve_at_empty(fd, resolved, VFS_PATH_MAX);
  return rc != 0 ? rc : vfs_chmod(resolved, mode);
}

/* fchown(2) of @fd: through its open file, which may have no name. */
static int64_t fd_chown(int fd, uid_t owner, gid_t group)
{
  struct file *f __free(fput) = fget(fd);
  char *resolved __free(kfree) = NULL;
  int rc;

  if (!f)
    return -EBADF;
  if (file_vfs(f))
    return vfs_fchown(file_vfs(f), owner, group);
  resolved = kmalloc(VFS_PATH_MAX);
  if (!resolved)
    return -ENOMEM;
  rc = fs_resolve_at_empty(fd, resolved, VFS_PATH_MAX);
  return rc != 0 ? rc : vfs_chown(resolved, owner, group);
}

int64_t sys_fchmod(int fd, mode_t mode)
{
  return fd_chmod(fd, mode);
}

int64_t sys_fchown(int fd, uid_t owner, gid_t group)
{
  return fd_chown(fd, owner, group);
}

int64_t sys_fchmodat2(int dirfd, const char *pathname, mode_t mode, int flags)
{
  char *resolved __free(kfree) = kmalloc(VFS_PATH_MAX);
  if (!resolved)
    return -ENOMEM;
  int rc;

  if (!process_get_current())
    return -ESRCH;

  rc = fs_resolve_fchmodat_path(dirfd, pathname, resolved, VFS_PATH_MAX, flags);
  if (rc == FCHMODAT_ON_FD)
    return fd_chmod(dirfd, mode);
  if (rc != 0)
    return rc;
  /* vfs_chmod() applies the Linux permission rule. */
  return vfs_chmod(resolved, mode);
}

/* fchmodat(2) has no flags argument (fs/open.c); fchmodat2(2) adds it. */
int64_t sys_fchmodat(int dirfd, const char *pathname, mode_t mode)
{
  return sys_fchmodat2(dirfd, pathname, mode, 0);
}

int64_t sys_fchownat(int dirfd, const char *pathname, uid_t owner, gid_t group,
		     int flags)
{
  char *resolved __free(kfree) = kmalloc(VFS_PATH_MAX);
  if (!resolved)
    return -ENOMEM;
  int rc;

  if (!process_get_current())
    return -ESRCH;

  rc = fs_resolve_fchmodat_path(dirfd, pathname, resolved, VFS_PATH_MAX, flags);
  if (rc == FCHMODAT_ON_FD)
    return fd_chown(dirfd, owner, group);
  if (rc != 0)
    return rc;
  /* vfs_chown() applies the Linux ownership rules. */
  return vfs_chown(resolved, owner, group);
}

int64_t sys_flock(int fd, int operation)
{
  struct file *f __free(fput) = fget(fd);

  if (!f)
    return -EBADF;
  /* Only a file of a file system has an open file description to lock. */
  return file_vfs(f) ? flock_file(file_vfs(f), operation) : -EINVAL;
}

int64_t sys_fchdir(int fd)
{
  struct file *f __free(fput) = fget(fd);

  if (!f)
    return -EBADF;
  if (file_path(f)[0] != '/')
    return -ENOTDIR;
  /* A kernel string: not sys_chdir(), which takes a user pointer. */
  return ir0_chdir_resolved(file_path(f));
}
