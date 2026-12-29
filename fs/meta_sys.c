/* SPDX-License-Identifier: GPL-3.0-only */
/**
 * IR0 Kernel — Core system software
 * Copyright (C) 2026  Iván Rodriguez
 *
 * File: meta_sys.c
 * Description: stat, chmod/chown, link, rename and flock syscalls.
 */

#include "fs_syscalls_internal.h"
#include "vfs_internal.h"
#include <ir0/dcache.h>
#include <ir0/file.h>
#include <ir0/fs_struct.h>
#include <ir0/inode.h>
#include <ir0/path_user.h>
#include <ir0/shmem.h>
#include <ir0/user_namespace.h>

/* fchmodat_path(): the call acts on its dirfd (> 0, not errno). */
#define FCHMODAT_ON_FD 1

static int64_t do_readlinkat(int dirfd, const char *pathname, char *buf,
                             size_t bufsiz)
{
  char *kbuf __free(putname) = __getname();
  struct user_name un;
  struct path link = { 0 };
  bool empty = false;
  size_t len;
  int rc;

  if (!kbuf)
    return -ENOMEM;
  if (!process_get_current() || !pathname || !buf)
    return -EFAULT;
  if (bufsiz == 0)
    return -EINVAL;

  /*
   * Linux do_readlinkat(): an empty name is @dirfd itself, a symlink an
   * O_PATH | O_NOFOLLOW open named; anything else there is ENOENT.
   */
  rc = user_name_get(dirfd, pathname, IR0_AT_EMPTY_PATH, &un);
  if (rc == 0)
  {
    empty = un.name[0] == '\0';
    rc = filename_lookup(un.dir, un.name, LOOKUP_PERM, &link);
  }
  if (rc == 0)
    rc = S_ISLNK(link.dentry->d_inode->i_mode)
             ? vfs_readlink(&link, kbuf, VFS_PATH_MAX)
             : empty ? -ENOENT : -EINVAL;
  path_put(&link);
  user_name_put(&un);
  if (rc < 0)
    return rc;
  len = (size_t)rc < bufsiz ? (size_t)rc : bufsiz;
  return copy_to_user(buf, kbuf, len) != 0 ? -EFAULT : (int64_t)len;
}

static int64_t do_symlinkat(const char *target, int linkdirfd,
                            const char *linkpath)
{
  char *target_copy __free(putname) = __getname();
  struct user_name un;
  long len;
  int rc;

  if (!target_copy)
    return -ENOMEM;
  if (!process_get_current() || !target || !linkpath)
    return -EFAULT;
  len = copy_path_from_user(target_copy, target, IR0_PATH_MAX);
  if (len < 0)
    return (int)len;
  rc = user_name_get(linkdirfd, linkpath, 0, &un);
  if (rc == 0)
    rc = vfs_symlink(target_copy, un.dir, un.name);
  user_name_put(&un);
  return rc;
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

/* @mnt may be NULL, here and in fs_fstatat_kernel(). */
static int64_t fs_fstat_kernel(int fd, stat_t *kst_out, struct stat_mount *mnt)
{
  struct fd f_fd __free(fdput) = fdget(fd);
  struct file *f = fd_file(f_fd);

  if (!f)
    return -EBADF;
  if (mnt && file_vfs(f) && file_vfs(f)->f_mnt)
  {
    const struct vfs_mount *m = file_vfs(f)->f_mnt;

    mnt->id = m->mnt_id;
    mnt->root = file_vfs(f)->inode == m->mnt_root->d_inode;
  }
  else if (mnt && file_path(f)[0] == '/')
  {
    struct vfs_mount *m = vfs_find_mount(file_path(f));

    mnt->id = m ? m->mnt_id : 0;
    mntput(m);
  }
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
  return sys_newfstatat(IR0_AT_FDCWD, pathname, buf, 0);
}

/*
 * fstatat(2) into a kernel stat_t: AT_EMPTY_PATH with "" describes dirfd
 * itself (Linux vfs_fstatat()), AT_SYMLINK_NOFOLLOW the link itself.
 */
static int64_t fs_fstatat_kernel(int dirfd, const char *pathname, int flags,
                                 stat_t *kst, struct stat_mount *mnt)
{
  struct user_name un;
  struct path file = { 0 };
  int64_t rc;

  memset(kst, 0, sizeof(*kst));
  rc = user_name_get(dirfd, pathname, flags, &un);
  if (rc == 0 && un.name[0] == '\0' && dirfd != IR0_AT_FDCWD)
  {
    user_name_put(&un);
    return fs_fstat_kernel(dirfd, kst, mnt);
  }
  if (rc == 0)
    rc = filename_lookup(un.dir, un.name, LOOKUP_PERM, &file);
  if (rc == 0 && !(flags & IR0_AT_SYMLINK_NOFOLLOW) &&
      S_ISLNK(file.dentry->d_inode->i_mode))
  {
    char *name __free(putname) = __getname();

    /* A magic link: what it names is no path. None is too deep for a name. */
    if (!name)
      rc = -ENOMEM;
    else if (d_absolute_path(&file, name, VFS_PATH_MAX) < 0)
      rc = 1;
    else
      rc = proc_ns_link_stat(name, kst);
    path_put(&file);
    if (rc != 1)
    {
      user_name_put(&un);
      return rc;
    }
    rc = filename_lookup(un.dir, un.name, LOOKUP_PERM | LOOKUP_FOLLOW, &file);
  }
  if (rc == 0)
    rc = inode_stat(file.dentry->d_inode, kst);
  if (rc == 0 && mnt)
  {
    mnt->id = file.mnt->mnt_id;
    mnt->root = file.dentry == file.mnt->mnt_root;
  }
  path_put(&file);
  user_name_put(&un);
  return rc;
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
  sx.stx_uid = from_kuid_munged(current_user_ns(), kst.st_uid);
  sx.stx_gid = from_kgid_munged(current_user_ns(), kst.st_gid);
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
  struct user_name un;
  int rc;

  if (!process_get_current() || !pathname)
    return -EFAULT;
  if (flags & ~AT_REMOVEDIR)
    return -EINVAL;
  rc = user_name_get(dirfd, pathname, 0, &un);
  /* rmdir(2): only an empty directory goes; unlink(2) of one is EISDIR. */
  if (rc == 0)
    rc = (flags & AT_REMOVEDIR) ? vfs_rmdir(un.dir, un.name)
                                : vfs_unlink(un.dir, un.name);
  user_name_put(&un);
  return rc;
}

int64_t sys_renameat(int olddirfd, const char *oldpath,
                     int newdirfd, const char *newpath)
{
  struct user_name old;
  struct user_name new = { 0 };
  int rc;

  if (!process_get_current() || !oldpath || !newpath)
    return -EFAULT;
  rc = user_name_get(olddirfd, oldpath, 0, &old);
  if (rc == 0)
    rc = user_name_get(newdirfd, newpath, 0, &new);
  if (rc == 0)
    rc = vfs_rename(old.dir, old.name, new.dir, new.name);
  user_name_put(&new);
  user_name_put(&old);
  return rc;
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
 * What fchmodat2(2) and fchownat(2) act on, in @out; or FCHMODAT_ON_FD when it
 * is @dirfd itself (an empty path, AT_EMPTY_PATH), which may have no name left.
 */
static int fchmodat_path(int dirfd, const char *pathname, int flags,
                         struct path *out)
{
  struct user_name un;
  int rc;

  memset(out, 0, sizeof(*out));
  if (flags & ~(IR0_AT_SYMLINK_NOFOLLOW | IR0_AT_EMPTY_PATH))
    return -EINVAL;
  rc = user_name_get(dirfd, pathname, flags, &un);
  /* An O_TMPFILE file has no place: its open file says what it is. */
  if (un.name && un.name[0] == '\0' && (flags & IR0_AT_EMPTY_PATH) &&
      dirfd != IR0_AT_FDCWD && (rc == 0 || rc == -EBADF))
    rc = FCHMODAT_ON_FD;
  if (rc == 0)
    rc = filename_lookup(un.dir, un.name,
                         LOOKUP_PERM | ((flags & IR0_AT_SYMLINK_NOFOLLOW)
                                            ? 0 : LOOKUP_FOLLOW),
                         out);
  user_name_put(&un);
  return rc;
}

/* fchmod(2) of @fd: through its open file, which may have no name. */
static int64_t fd_chmod(int fd, mode_t mode)
{
  struct file *f __free(fput) = fget(fd);
  struct path file;
  int rc;

  if (!f)
    return -EBADF;
  if (file_vfs(f))
    return vfs_fchmod(file_vfs(f), mode);
  rc = file_get_path(f, &file);
  if (rc == 0)
    rc = vfs_chmod(&file, mode);
  path_put(&file);
  return rc;
}

/* fchown(2) of @fd, in the same way. The ids are the kernel's. */
static int64_t fd_chown(int fd, uid_t owner, gid_t group)
{
  struct file *f __free(fput) = fget(fd);
  struct path file;
  int rc;

  if (!f)
    return -EBADF;
  if (file_vfs(f))
    return vfs_fchown(file_vfs(f), owner, group);
  rc = file_get_path(f, &file);
  if (rc == 0)
    rc = vfs_chown(&file, owner, group);
  path_put(&file);
  return rc;
}

int64_t sys_fchmod(int fd, mode_t mode)
{
  return fd_chmod(fd, mode);
}

int64_t sys_fchown(int fd, uid_t owner, gid_t group)
{
  if (current_make_kuid(&owner) != 0 || current_make_kgid(&group) != 0)
    return -EINVAL;
  return fd_chown(fd, owner, group);
}

int64_t sys_fchmodat2(int dirfd, const char *pathname, mode_t mode, int flags)
{
  struct path file;
  int64_t rc = fchmodat_path(dirfd, pathname, flags, &file);

  if (rc == FCHMODAT_ON_FD)
    return fd_chmod(dirfd, mode);
  /* vfs_chmod() applies the Linux permission rule. */
  if (rc == 0)
    rc = vfs_chmod(&file, mode);
  path_put(&file);
  return rc;
}

/* fchmodat(2) has no flags argument (fs/open.c); fchmodat2(2) adds it. */
int64_t sys_fchmodat(int dirfd, const char *pathname, mode_t mode)
{
  return sys_fchmodat2(dirfd, pathname, mode, 0);
}

int64_t sys_fchownat(int dirfd, const char *pathname, uid_t owner, gid_t group,
		     int flags)
{
  struct path file;
  int64_t rc = fchmodat_path(dirfd, pathname, flags, &file);

  /* Linux: a wrong path is told before a wrong id. */
  if (rc >= 0 &&
      (current_make_kuid(&owner) != 0 || current_make_kgid(&group) != 0))
    rc = -EINVAL;
  if (rc == FCHMODAT_ON_FD)
    return fd_chown(dirfd, owner, group);
  /* vfs_chown() applies the Linux ownership rules. */
  if (rc == 0)
    rc = vfs_chown(&file, owner, group);
  path_put(&file);
  return rc;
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
  struct vfs_file *vf = f ? file_vfs(f) : NULL;
  struct path path;
  stat_t st;
  int rc;

  if (!f)
    return -EBADF;
  if (!vf || !vf->f_dentry || !vf->inode || !S_ISDIR(vf->inode->i_mode))
    return -ENOTDIR;
  rc = inode_stat(vf->inode, &st);
  if (rc != 0)
    return rc;
  if (inode_permission(vf->inode, ir0_current_cred(), &st, ACCESS_EXEC) != 0)
    return -EACCES;
  path.mnt = vf->f_mnt;
  path.dentry = vf->f_dentry;
  set_fs_pwd(&path);
  return 0;
}
