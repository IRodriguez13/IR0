/**
 * IR0 Kernel — Core system software
 * Copyright (C) 2026  Iván Rodriguez
 *
 * This file is part of the IR0 Operating System.
 * Distributed under the terms of the GNU General Public License v3.0.
 * See the LICENSE file in the project root for full license information.
 *
 * File: path_sys.c
 * Description: path-based filesystem syscalls (split from syscalls.c)
 */

/* SPDX-License-Identifier: GPL-3.0-only */

#include <ir0/capability.h>
#include <ir0/process.h>
#include "fs_syscalls_internal.h"
#include <config.h>
#include <ir0/chmod.h>
#include <ir0/copy_user.h>
#include <ir0/errno.h>
#include <ir0/fcntl.h>
#include <ir0/path.h>
#include <ir0/path_user.h>
#include <ir0/fs_struct.h>
#include <ir0/procfs.h>
#include <ir0/cred.h>
#include <ir0/stat.h>
#include <ir0/utimens.h>
#include <ir0/vfs.h>
#include <ir0/statfs.h>
#include <ir0/syscall.h>
#include <ir0/shmem.h>
#include <ir0/kmem.h>
#include <stddef.h>
#include <string.h>

/* Linux strndup_user(.., PATH_MAX) for the mount(2) source and type. */
#define MOUNT_STRING_MAX 4096
/* Linux include/uapi/linux/falloc.h and FALLOC_FL_SUPPORTED_MASK. */
#define FALLOC_FL_KEEP_SIZE	0x01
#define FALLOC_FL_PUNCH_HOLE	0x02
#define FALLOC_SUPPORTED_MASK	0x7f
/* Linux include/uapi/linux/fadvise.h: NORMAL .. NOREUSE. */
#define POSIX_FADV_WILLNEED	3
#define POSIX_FADV_NOREUSE	5

/*
 * Linux copy_mount_string(): strndup_user(@ustr, PATH_MAX). A NULL string
 * stays NULL; one with no NUL in its first PATH_MAX bytes is -EINVAL.
 */
static int mount_copy_string(const char *ustr, char **out)
{
  char *k;
  long len;

  *out = NULL;
  if (!ustr)
    return 0;
  k = kmalloc(MOUNT_STRING_MAX);
  if (!k)
    return -ENOMEM;
  len = strncpy_from_user(k, ustr, MOUNT_STRING_MAX);
  if (len < 0 || len == MOUNT_STRING_MAX)
  {
    kfree(k);
    return len < 0 ? (int)len : -EINVAL;
  }
  *out = k;
  return 0;
}

/*
 * Linux copy_mount_options(): the data, up to a page of it, as a string the
 * filesystem parses (its type's parse_options()).
 */
static int mount_copy_data(const void *udata, char **out)
{
  char *k;
  long len;

  *out = NULL;
  if (!udata)
    return 0;
  k = kmalloc(MOUNT_STRING_MAX + 1);
  if (!k)
    return -ENOMEM;
  len = strncpy_from_user(k, udata, MOUNT_STRING_MAX);
  if (len < 0)
  {
    kfree(k);
    return (int)len;
  }
  k[len] = '\0';
  *out = k;
  return 0;
}

/* An unknown type too: vfs_mount() refuses it. */
static int mount_type_has_disk(const char *fstype)
{
  const struct file_system_type *t;

  for (t = vfs_get_fstypes(); t; t = t->next)
    if (strcmp(t->name, fstype) == 0 ||
        (t->alias && strcmp(t->alias, fstype) == 0))
      return (t->fs_flags & FS_REQUIRES_DEV) != 0;
  return 1;
}

/*
 * Linux do_loopback(): @target shows the directory or file @source names,
 * and with MS_REC the mounts below it.
 */
static int64_t mount_bind(const char *source, const char *target,
                          unsigned long flags)
{
  char *source_resolved __free(kfree) = kmalloc(VFS_PATH_MAX);
  struct inode *ns;
  stat_t src_st;
  stat_t dst_st;
  int rc;

  if (!source_resolved)
    return -ENOMEM;
  if (!capable(CAP_SYS_ADMIN))
    return -EPERM;
  rc = ir0_resolve_kpath_at(NULL, source, source_resolved, VFS_PATH_MAX);
  if (rc != 0)
    return rc;
  /* A magic link: what it names is no path. */
  rc = proc_ns_link_inode(source_resolved, &ns);
  if (rc == 0)
  {
    rc = vfs_stat(target, &dst_st);
    if (rc == 0)
      rc = S_ISDIR(dst_st.st_mode) ? -ENOTDIR : ns_bind_mount(ns, target);
    iput(ns);
    return rc;
  }
  if (rc == 1)
    rc = vfs_follow_symlinks(source_resolved, VFS_PATH_MAX);
  if (rc == 0)
    rc = vfs_stat(source_resolved, &src_st);
  if (rc == 0)
    rc = vfs_stat(target, &dst_st);
  if (rc != 0)
    return rc;
  /* Linux graft_tree(): a directory only on a directory. */
  if (S_ISDIR(src_st.st_mode) != S_ISDIR(dst_st.st_mode))
    return -ENOTDIR;
  return vfs_bind_mount(source_resolved, target, flags & IR0_MS_REC);
}

/* sys_mount() after the source and type strings reached the kernel. */
static int64_t mount_strings(const char *dev_copy, const char *mountpoint,
                             const char *fstype, unsigned long flags,
                             const char *data)
{
  char *mountpoint_resolved __free(kfree) = kmalloc(VFS_PATH_MAX);
  if (!mountpoint_resolved)
    return -ENOMEM;
  char *dev_resolved __free(kfree) = kmalloc(VFS_PATH_MAX);
  if (!dev_resolved)
    return -ENOMEM;
  const char *mount_path;
  const char *dev_path;
  const char *mount_fstype;
  int dev_is_pseudo = 0;
  int rc;

  if (!mountpoint)
    return -EFAULT;

  /* Linux user_path_at(LOOKUP_FOLLOW): a link, /proc/self/fd/N too. */
  rc = ir0_resolve_user_path(mountpoint, mountpoint_resolved, VFS_PATH_MAX);
  if (rc == 0)
    rc = vfs_follow_symlinks(mountpoint_resolved, VFS_PATH_MAX);
  if (rc != 0)
    return rc;
  mount_path = mountpoint_resolved;

  /* Linux remount via flags (mount(2) MS_REMOUNT, e.g. remount read-only). */
  if (flags & IR0_MS_REMOUNT)
    return vfs_remount(mount_path, flags);
  if (flags & IR0_MS_BIND)
  {
    if (!dev_copy)
      return -EFAULT;
    return mount_bind(dev_copy, mount_path, flags);
  }
  /* Linux path_mount(): a propagation type changes the mount there only. */
  if (flags & IR0_MS_PROPAGATION)
    return vfs_change_propagation(mount_path, flags);
  /* Linux path_mount(): MS_MOVE relocates the mount named by the source. */
  if (flags & IR0_MS_MOVE)
  {
    if (!dev_copy)
      return -EFAULT;
    rc = ir0_resolve_kpath_at(NULL, dev_copy, dev_resolved, VFS_PATH_MAX);
    if (rc == 0)
      rc = vfs_follow_symlinks(dev_resolved, VFS_PATH_MAX);
    if (rc != 0)
      return rc;
    return vfs_move_mount(dev_resolved, mount_path);
  }

  if (!dev_copy)
    return -EFAULT;

  mount_fstype = fstype && fstype[0] ? fstype : CONFIG_ROOT_FILESYSTEM;

  /* Without a disk the source is any string, not a path (Linux). */
  if (!mount_type_has_disk(mount_fstype))
  {
    dev_is_pseudo = 1;
    dev_path = dev_copy;
  }
  else
  {
    rc = ir0_resolve_kpath_at(NULL, dev_copy, dev_resolved, VFS_PATH_MAX);
    if (rc != 0)
      return rc;
    dev_path = dev_resolved;
  }

  /* Legacy string remount for IR0 recovery helpers. */
  if (strcmp(dev_copy, "remount") == 0)
  {
    unsigned long remount_flags = IR0_MS_REMOUNT;

    if (strcmp(mount_fstype, "ro") == 0 ||
        strcmp(mount_fstype, "remount,ro") == 0)
      remount_flags |= IR0_MS_RDONLY;
    else if (strcmp(mount_fstype, "rw") != 0 &&
             strcmp(mount_fstype, "remount,rw") != 0)
      return -EINVAL;
    return vfs_remount(mount_path, remount_flags);
  }

  /* Validate device path unless pseudo device was allowed. */
  if (!dev_is_pseudo && (dev_path[0] != '/' || strlen(dev_path) >= VFS_PATH_MAX))
    return -EINVAL;

  /* Validate mountpoint path */
  if (mount_path[0] != '/' || strlen(mount_path) >= VFS_PATH_MAX)
    return -EINVAL;

  /* Check if mountpoint exists and is a directory */
  stat_t st;
  if (vfs_stat(mount_path, &st) < 0)
    return -ENOENT;
  if (!S_ISDIR(st.st_mode))
    return -ENOTDIR;
  rc = vfs_mount(dev_path, mount_path, mount_fstype, data);
  if (rc < 0)
    return rc;

  if (flags & (IR0_MS_RDONLY | IR0_MS_NOSUID))
  {
    rc = vfs_remount(mount_path, IR0_MS_REMOUNT | flags);
    if (rc < 0)
      return rc;
  }

  return 0;
}

/*
 * Linux mount(2): mount(source, target, fstype, flags, data).
 * Remount: flags & MS_REMOUNT — source/fstype/data ignored (man7 mount.2).
 * Legacy IR0 recovery still accepts mount("remount", path, "ro"|"rw", 0, NULL).
 *
 * As in Linux ksys_mount(), the type and the source are copied before the
 * target is looked up.
 */
int64_t sys_mount(const char *dev, const char *mountpoint, const char *fstype,
		  unsigned long flags, const void *data)
{
  char *fstype_k;
  char *dev_k;
  char *data_k = NULL;
  int64_t rc;

  if (!process_get_current())
    return -ESRCH;

  rc = mount_copy_string(fstype, &fstype_k);
  if (rc != 0)
    return rc;
  rc = mount_copy_string(dev, &dev_k);
  if (rc == 0)
    rc = mount_copy_data(data, &data_k);
  if (rc == 0)
    rc = mount_strings(dev_k, mountpoint, fstype_k, flags, data_k);
  kfree(data_k);
  kfree(dev_k);
  kfree(fstype_k);
  return rc;
}

int64_t sys_umount(const char *target, int flags)
{
  char *target_resolved __free(kfree) = kmalloc(VFS_PATH_MAX);
  if (!target_resolved)
    return -ENOMEM;
  int rc;

  if (!process_get_current())
    return -ESRCH;
  if (!target)
    return -EFAULT;

  if (flags & ~(IR0_MNT_FORCE | IR0_MNT_DETACH | IR0_MNT_EXPIRE | IR0_UMOUNT_NOFOLLOW))
    return -EINVAL;
  if ((flags & IR0_MNT_EXPIRE) && (flags & (IR0_MNT_FORCE | IR0_MNT_DETACH)))
    return -EINVAL;

  rc = ir0_resolve_user_path(target, target_resolved, VFS_PATH_MAX);
  if (rc != 0)
    return rc;
  /* The name of a mount point is no link, and a walk would enter the mount. */
  if (vfs_is_mountpoint(target_resolved))
    return vfs_umount(target_resolved, flags);
  if (!(flags & IR0_UMOUNT_NOFOLLOW))
    rc = vfs_follow_symlinks(target_resolved, VFS_PATH_MAX);
  if (rc != 0)
    return rc;

  if (target_resolved[0] != '/' || strlen(target_resolved) >= VFS_PATH_MAX)
    return -EINVAL;

  stat_t st;
  if (vfs_stat(target_resolved, &st) < 0)
    return -ENOENT;

  return vfs_umount(target_resolved, flags);
}

int64_t sys_sync(void)
{
  return vfs_sync();
}

/*
 * fsync(2)/fdatasync(2).
 *
 * IR0 tracks no per-file dirty state, so the flush is the global vfs_sync():
 * flushing more than the requested file still satisfies the guarantee that
 * this file's data reached the backing store. Descriptors with no backing
 * store (pseudo-fs, devfs, memfd) have nothing to write back and return 0;
 * pipes and sockets return -EINVAL, as Linux does for special files that do
 * not support synchronization (fsync(2) ERRORS).
 */
int64_t sys_fsync(int fd)
{
  struct file *f __free(fput) = fget(fd);

  if (!f)
    return -EBADF;
  return f->op->fsync ? f->op->fsync(f) : -EINVAL;
}

int64_t sys_fdatasync(int fd)
{
  return sys_fsync(fd);
}

int64_t sys_mkdir(const char *pathname, mode_t mode)
{
  char *resolved __free(kfree) = kmalloc(VFS_PATH_MAX);
  if (!resolved)
    return -ENOMEM;
  int rc;

  if (!process_get_current())
    return -ESRCH;
  if (!pathname)
    return -EFAULT;

  rc = ir0_resolve_user_path(pathname, resolved, VFS_PATH_MAX);
  if (rc != 0)
    return rc;

  return vfs_mkdir(resolved, (int)mode);
}

int64_t sys_mkdirat(int dirfd, const char *pathname, mode_t mode)
{
  char *resolved __free(kfree) = kmalloc(VFS_PATH_MAX);
  if (!resolved)
    return -ENOMEM;
  int rc;

  if (!process_get_current())
    return -ESRCH;
  if (!pathname)
    return -EFAULT;

  rc = ir0_resolve_path_at(dirfd, pathname, resolved, VFS_PATH_MAX);
  if (rc != 0)
    return rc;

  return vfs_mkdir(resolved, (int)mode);
}

/* Linux: chmod(2) is fchmodat(AT_FDCWD), the last symlink followed. */
int64_t sys_chmod(const char *path, mode_t mode)
{
  return sys_fchmodat(IR0_AT_FDCWD, path, mode);
}

/* Linux do_fchownat(): chown(2) follows the last symlink, lchown(2) not. */
int64_t sys_chown(const char *path, uid_t owner, gid_t group)
{
  return sys_fchownat(IR0_AT_FDCWD, path, owner, group, 0);
}

int64_t sys_lchown(const char *path, uid_t owner, gid_t group)
{
  return sys_fchownat(IR0_AT_FDCWD, path, owner, group,
                      IR0_AT_SYMLINK_NOFOLLOW);
}

/* linkat(2) flag bits (linux/fcntl.h). */
#define LINKAT_AT_SYMLINK_FOLLOW 0x400
#define LINKAT_AT_EMPTY_PATH 0x1000

/*
 * linkat(2) of the caller's open file @fd (AT_EMPTY_PATH, or a followed
 * /proc/<pid>/fd/<n> magic link): the file itself gets the name
 * @new_resolved, even one with no name left (an O_TMPFILE file).
 */
static int64_t linkat_open_file(int fd, const char *new_resolved)
{
  struct file *file __free(fput) = NULL;
  struct vfs_file *f;

  if (fd == IR0_AT_FDCWD)
    return -EPERM; /* the cwd: a directory */
  file = fget(fd);
  if (!file)
    return -EBADF;
  /* Pipes, sockets and the other anonymous files live on no mount here. */
  f = file_vfs(file);
  if (!f)
    return -EXDEV;
  if (f->inode)
    return vfs_link_inode(f->inode, new_resolved);
  return vfs_link(f->path, new_resolved);
}

/*
 * sys_linkat - linkat(2): give the file at @oldpath a second name. Without
 * AT_SYMLINK_FOLLOW a symlink is linked itself; with it a /proc/<pid>/fd/<n>
 * link of the caller names its open file. AT_EMPTY_PATH links the open
 * file @olddirfd and needs CAP_DAC_READ_SEARCH; without it an
 * empty path stays ENOENT.
 */
int64_t sys_linkat(int olddirfd, const char *oldpath, int newdirfd,
                   const char *newpath, int flags)
{
  char *old_resolved __free(kfree) = kmalloc(VFS_PATH_MAX);
  if (!old_resolved)
    return -ENOMEM;
  char *new_resolved __free(kfree) = kmalloc(VFS_PATH_MAX);
  if (!new_resolved)
    return -ENOMEM;
  pid_t pid;
  int fd;
  int rc;

  if (!process_get_current())
    return -ESRCH;
  if (flags & ~(LINKAT_AT_SYMLINK_FOLLOW | LINKAT_AT_EMPTY_PATH))
    return -EINVAL;

  if (flags & LINKAT_AT_EMPTY_PATH)
  {
    char first;

    if (!oldpath || copy_from_user(&first, oldpath, sizeof(first)) != 0)
      return -EFAULT;
    if (first == '\0')
    {
      if (!capable(CAP_DAC_READ_SEARCH))
        return -ENOENT;
      rc = ir0_resolve_path_at(newdirfd, newpath, new_resolved,
                               VFS_PATH_MAX);
      return rc != 0 ? rc : linkat_open_file(olddirfd, new_resolved);
    }
  }

  rc = ir0_resolve_path_at(olddirfd, oldpath, old_resolved,
                           VFS_PATH_MAX);
  if (rc != 0)
    return rc;
  if (flags & LINKAT_AT_SYMLINK_FOLLOW)
  {
    /* Linux proc_fd_link(): the magic link is the open file. */
    if (proc_fd_link_parse(old_resolved, &pid, &fd) == 0 &&
        (pid <= 0 || pid == process_get_current()->tgid))
    {
      rc = ir0_resolve_path_at(newdirfd, newpath, new_resolved,
                               VFS_PATH_MAX);
      return rc != 0 ? rc : linkat_open_file(fd, new_resolved);
    }
    rc = vfs_follow_symlinks(old_resolved, VFS_PATH_MAX);
    if (rc != 0)
      return rc;
  }

  rc = ir0_resolve_path_at(newdirfd, newpath, new_resolved,
                           VFS_PATH_MAX);
  if (rc != 0)
    return rc;

  return vfs_link(old_resolved, new_resolved);
}

int64_t sys_link(const char *oldpath, const char *newpath)
{
  return sys_linkat(IR0_AT_FDCWD, oldpath, IR0_AT_FDCWD, newpath, 0);
}

/**
 * sys_rename - Rename/move file (POSIX)
 * @oldpath: Source path
 * @newpath: Destination path
 *
 * Returns: 0 on success, negative error code on failure
 */
int64_t sys_rename(const char *oldpath, const char *newpath)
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

  rc = ir0_resolve_user_path(oldpath, old_resolved, VFS_PATH_MAX);
  if (rc != 0)
    return rc;

  rc = ir0_resolve_user_path(newpath, new_resolved, VFS_PATH_MAX);
  if (rc != 0)
    return rc;

  return vfs_rename(old_resolved, new_resolved);
}

/**
 * sys_access - Check file access (POSIX)
 * @pathname: Path to check
 * @mode: F_OK, R_OK, W_OK, X_OK
 *
 * Returns: 0 if accessible, negative error code on failure
 */
/* access(2) of the resolved @path with Linux @mode (R_OK, W_OK, X_OK). */
static int64_t access_check(const char *path, int mode,
                            const struct ir0_task_cred *cred)
{
  int access = 0;

  if (mode & ~7)
    return -EINVAL;
  if (mode & 4)
    access |= ACCESS_READ;
  if (mode & 2)
    access |= ACCESS_WRITE;
  if (mode & 1)
    access |= ACCESS_EXEC;
  return vfs_permission(path, access, cred);
}

int64_t sys_access(const char *pathname, int mode)
{
  struct ir0_task_cred cred;
  char *resolved __free(kfree) = kmalloc(VFS_PATH_MAX);
  if (!resolved)
    return -ENOMEM;
  int rc;

  if (!process_get_current() || !pathname)
    return -EFAULT;

  rc = ir0_resolve_user_path(pathname, resolved, VFS_PATH_MAX);
  if (rc != 0)
    return rc;
  /* Linux: the last symlink is followed (a link to nothing is ENOENT). */
  rc = vfs_follow_symlinks(resolved, VFS_PATH_MAX);
  if (rc != 0)
    return rc;

  /*
   * Linux access(2): real uid/gid + supplementary groups, not effective
   * (access_override_creds()); AT_EACCESS is only on faccessat.
   */
  access_override_creds(&cred);
  return access_check(resolved, mode, &cred);
}

int64_t sys_faccessat2(int dirfd, const char *pathname, int mode, int flags)
{
  struct ir0_task_cred cred;
  char *resolved __free(kfree) = kmalloc(VFS_PATH_MAX);
  if (!resolved)
    return -ENOMEM;
  int rc;
  int masked_flags;

  if (!process_get_current() || !pathname)
    return -EFAULT;
  masked_flags = flags & ~(IR0_AT_EACCESS | IR0_AT_SYMLINK_NOFOLLOW);
  if (masked_flags != 0)
    return -EINVAL;

  rc = ir0_resolve_path_at(dirfd, pathname, resolved, VFS_PATH_MAX);
  /* Linux: the last symlink is followed unless AT_SYMLINK_NOFOLLOW. */
  if (rc == 0 && !(flags & IR0_AT_SYMLINK_NOFOLLOW))
    rc = vfs_follow_symlinks(resolved, VFS_PATH_MAX);
  if (rc != 0)
    return rc;

  /* Linux faccessat(2): real IDs unless AT_EACCESS (then effective). */
  if (flags & IR0_AT_EACCESS)
    cred = *ir0_current_cred();
  else
    access_override_creds(&cred);
  return access_check(resolved, mode, &cred);
}

/* faccessat(2) has no flags argument (fs/open.c); faccessat2(2) adds it. */
int64_t sys_faccessat(int dirfd, const char *pathname, int mode)
{
  return sys_faccessat2(dirfd, pathname, mode, 0);
}

/**
 * sys_rmdir - Remove directory (POSIX)
 * @pathname: Path to directory to remove
 *
 * POSIX: only removes empty directories (ENOTEMPTY if non-empty).
 *
 * Returns: 0 on success, negative error code on failure
 */
int64_t sys_rmdir(const char *pathname)
{
  char *resolved __free(kfree) = kmalloc(VFS_PATH_MAX);
  if (!resolved)
    return -ENOMEM;
  int rc;

  if (!process_get_current() || !pathname)
    return -EFAULT;

  rc = ir0_resolve_user_path(pathname, resolved, VFS_PATH_MAX);
  if (rc != 0)
    return rc;

  return vfs_rmdir(resolved);
}

/*
 * The directory a resolved name reaches, as a reference for the cwd or the
 * root: a final symlink is followed, and entering it needs search (exec)
 * permission (Linux set_fs_pwd() callers: chdir, fchdir, chroot).
 */
static int64_t dir_path_get(const char *pathname, struct path *out)
{
  char *dir __free(kfree) = kmalloc(VFS_PATH_MAX);
  if (!dir)
    return -ENOMEM;
  int64_t ret;
  stat_t st;

  if (!pathname || pathname[0] == '\0')
    return -ENOENT;
  if (is_absolute_path(pathname))
  {
    if (strlen(pathname) >= VFS_PATH_MAX)
      return -ENAMETOOLONG;
    memcpy(dir, pathname, strlen(pathname) + 1);
  }
  else
  {
    ret = ir0_resolve_kpath_at(NULL, pathname, dir, VFS_PATH_MAX);
    if (ret != 0)
      return ret;
  }

  ret = vfs_follow_symlinks(dir, VFS_PATH_MAX);
  if (ret < 0)
    return ret;
  ret = vfs_stat(dir, &st);
  if (ret < 0)
    return ret;
  if (!S_ISDIR(st.st_mode))
    return -ENOTDIR;
  ret = vfs_permission(dir, ACCESS_EXEC, ir0_current_cred());
  if (ret != 0)
    return ret;
  return kern_path(dir, out);
}

int64_t ir0_chdir_resolved(const char *pathname)
{
  struct path path;
  int64_t ret;

  if (!process_get_current() || !pathname)
    return -EFAULT;
  ret = dir_path_get(pathname, &path);
  if (ret != 0)
    return ret;
  set_fs_pwd(&path);
  path_put(&path);
  return 0;
}

int64_t sys_chdir(const char *pathname)
{
  char *resolved __free(kfree) = kmalloc(VFS_PATH_MAX);
  if (!resolved)
    return -ENOMEM;
  int rc;

  if (!process_get_current() || !pathname)
    return -EFAULT;

  rc = ir0_resolve_user_path(pathname, resolved, VFS_PATH_MAX);
  if (rc != 0)
    return rc;

  return ir0_chdir_resolved(resolved);
}

/* Linux sys_getcwd(): the name of the pwd reference, below the root. */
int64_t sys_getcwd(char *buf, size_t size)
{
  char *page __free(kfree) = kmalloc(VFS_PATH_MAX);
  if (!page)
    return -ENOMEM;
  struct path pwd;
  int len;

  if (!process_get_current())
    return -ESRCH;

  get_fs_pwd(process_get_current(), &pwd);
  len = d_path(&pwd, page, VFS_PATH_MAX);
  path_put(&pwd);
  if (len < 0)
    return len;
  /* The name and its NUL fit one page (PATH_MAX) or it is ENAMETOOLONG. */
  if ((size_t)len + 1 > IR0_PATH_MAX)
    return -ENAMETOOLONG;
  /* Too short is ERANGE before the copy can fault. */
  if ((size_t)len + 1 > size)
    return -ERANGE;

  if (copy_to_user(buf, page, (size_t)len + 1) != 0)
    return -EFAULT;

  /* Linux sys_getcwd() returns the length including the NUL. */
  return (int64_t)len + 1;
}

int64_t sys_chroot(const char *path)
{
  char *resolved __free(kfree) = kmalloc(VFS_PATH_MAX);
  if (!resolved)
    return -ENOMEM;
  struct path root;
  int64_t ret;

  if (!process_get_current() || !path)
    return -EFAULT;

  ret = ir0_resolve_user_path(path, resolved, VFS_PATH_MAX);
  if (ret != 0)
    return ret;
  ret = dir_path_get(resolved, &root);
  if (ret != 0)
    return ret;
  if (!capable(CAP_SYS_CHROOT))
  {
    path_put(&root);
    return -EPERM;
  }

  /* Linux: does not change cwd. Absolute paths after this use the new root. */
  set_fs_root(&root);
  path_put(&root);
  return 0;
}

int64_t sys_pivot_root(const char *new_root, const char *put_old)
{
  char *new_resolved __free(kfree) = kmalloc(VFS_PATH_MAX);
  if (!new_resolved)
    return -ENOMEM;
  char *old_resolved __free(kfree) = kmalloc(VFS_PATH_MAX);
  if (!old_resolved)
    return -ENOMEM;
  int64_t ret;

  if (!process_get_current() || !new_root || !put_old)
    return -EFAULT;
  ret = ir0_resolve_user_path(new_root, new_resolved, VFS_PATH_MAX);
  if (ret != 0)
    return ret;
  ret = ir0_resolve_user_path(put_old, old_resolved, VFS_PATH_MAX);
  if (ret != 0)
    return ret;
  /* Linux SYSCALL_DEFINE2(pivot_root): path_pivot_root() after lookup. */
  return vfs_pivot_root(new_resolved, old_resolved);
}

int64_t sys_utimensat(int dirfd, const char *pathname,
                      const struct timespec *times, int flags)
{
  char *resolved __free(kfree) = kmalloc(VFS_PATH_MAX);
  if (!resolved)
    return -ENOMEM;
  struct timespec ktimes[2];
  char first = '\0';
  int rc;

  if (!process_get_current())
    return -EFAULT;
  if (pathname && (flags & IR0_AT_EMPTY_PATH) &&
      copy_from_user(&first, pathname, sizeof(first)) != 0)
    return -EFAULT;

  /*
   * futimens(fd, times) is utimensat(fd, NULL, times, 0), and Linux
   * do_utimes() takes AT_EMPTY_PATH with "" the same way: the file of
   * @dirfd, an O_PATH one too.
   */
  if (!pathname && dirfd == IR0_AT_FDCWD)
    return -EBADF;
  if (!pathname || ((flags & IR0_AT_EMPTY_PATH) && first == '\0'))
  {
    rc = fs_resolve_at_empty(dirfd, resolved, VFS_PATH_MAX);
    if (rc != 0)
      return rc;
    flags = 0;
  }
  else
  {
    rc = ir0_resolve_path_at(dirfd, pathname, resolved, VFS_PATH_MAX);
    /* A symlink at the end is followed (/proc/self/fd/N too). */
    if (rc == 0 && !(flags & IR0_AT_SYMLINK_NOFOLLOW))
      rc = vfs_follow_symlinks(resolved, VFS_PATH_MAX);
    if (rc != 0)
      return rc;
  }

  if (times)
  {
    if (copy_from_user(ktimes, times, sizeof(ktimes)) != 0)
      return -EFAULT;
    return ir0_utimensat_path(resolved, ktimes, flags);
  }

  return ir0_utimensat_path(resolved, NULL, flags);
}

/* unlink(2) is unlinkat(AT_FDCWD, path, 0): one path, one permission check. */
int64_t sys_unlink(const char *pathname)
{
  return sys_unlinkat(IR0_AT_FDCWD, pathname, 0);
}

int64_t sys_truncate(const char *pathname, off_t length)
{
  char *resolved __free(kfree) = kmalloc(VFS_PATH_MAX);
  if (!resolved)
    return -ENOMEM;
  int rc;

  if (!process_get_current() || !pathname)
    return -EFAULT;
  if (length < 0)
    return -EINVAL;

  rc = ir0_resolve_user_path(pathname, resolved, VFS_PATH_MAX);
  if (rc != 0)
    return rc;

  return vfs_truncate(resolved, (size_t)length);
}

int64_t sys_ftruncate(int fd, off_t length)
{
  struct file *f __free(fput) = NULL;
  stat_t st;

  if (length < 0)
    return -EINVAL;
  f = fget(fd);
  if (!f)
    return -EBADF;
  /*
   * Linux do_ftruncate(): only a regular file open for writing; anything
   * else (read-only fd, pipe, socket, pseudo file, directory) is EINVAL.
   */
  if (!file_writable(f))
    return -EINVAL;
  if (file_is(f, FILE_SHMEM))
    return shmem_truncate(f, (uint64_t)length);
  if (!file_vfs(f) || vfs_fstat(file_vfs(f), &st) != 0 || !S_ISREG(st.st_mode))
    return -EINVAL;
  return vfs_ftruncate(file_vfs(f), (size_t)length);
}

/*
 * Linux vfs_fallocate(): its checks in its order, then the file's own
 * fallocate, EOPNOTSUPP for one without (glibc posix_fallocate(3) then
 * writes the zeros itself).
 */
int64_t sys_fallocate(int fd, int mode, off_t offset, off_t len)
{
  struct file *f __free(fput) = NULL;
  stat_t st;

  if (offset < 0 || len <= 0)
    return -EINVAL;
  if (mode & ~FALLOC_SUPPORTED_MASK)
    return -EOPNOTSUPP;
  if ((mode & FALLOC_FL_PUNCH_HOLE) && !(mode & FALLOC_FL_KEEP_SIZE))
    return -EOPNOTSUPP;
  f = fget(fd);
  if (!f)
    return -EBADF;
  if (!file_writable(f))
    return -EBADF;
  if (file_is(f, FILE_PIPE))
    return -ESPIPE;
  if ((uint64_t)offset + (uint64_t)len > (uint64_t)INT64_MAX)
    return -EFBIG;
  if (file_is(f, FILE_SHMEM))
    return shmem_fallocate(f, mode, (uint64_t)offset, (uint64_t)len);
  if (!file_vfs(f) || vfs_fstat(file_vfs(f), &st) != 0)
    return -ENODEV;
  if (S_ISFIFO(st.st_mode))
    return -ESPIPE;
  if (S_ISDIR(st.st_mode))
    return -EISDIR;
  if (!S_ISREG(st.st_mode) && !S_ISBLK(st.st_mode))
    return -ENODEV;
  return vfs_fallocate(file_vfs(f), mode, (uint64_t)offset, (uint64_t)len);
}

/* The S_IFMT type of @f's inode, or 0 when it has no name in a file system. */
static mode_t file_type_mode(struct file *f)
{
  stat_t st;

  if (!file_vfs(f) || vfs_fstat(file_vfs(f), &st) != 0)
    return 0;
  return st.st_mode & S_IFMT;
}

/*
 * posix_fadvise(2), Linux generic_fadvise(): IR0 keeps no page cache to
 * tune, so valid advice on anything but a FIFO is accepted and changes
 * nothing. A FIFO is ESPIPE, a negative length or unknown advice EINVAL.
 */
static int64_t file_fadvise(struct file *f, off_t len, int advice)
{
  if (file_is(f, FILE_PIPE) || S_ISFIFO(file_type_mode(f)))
    return -ESPIPE;
  if (len < 0 || advice < 0 || advice > POSIX_FADV_NOREUSE)
    return -EINVAL;
  return 0;
}

int64_t sys_fadvise64(int fd, off_t offset, off_t len, int advice)
{
  struct file *f __free(fput) = fget(fd);

  (void)offset;
  if (!f)
    return -EBADF;
  return file_fadvise(f, len, advice);
}

/*
 * readahead(2), Linux ksys_readahead(): only a regular file or a block
 * device can read ahead (EINVAL otherwise, a pipe included), the
 * descriptor must be open for reading, and the rest is
 * fadvise(POSIX_FADV_WILLNEED).
 */
int64_t sys_readahead(int fd, off_t offset, size_t count)
{
  struct file *f __free(fput) = fget(fd);
  mode_t type;

  (void)offset;
  if (!f)
    return -EBADF;
  type = file_type_mode(f);
  if (!file_is(f, FILE_SHMEM) && !S_ISREG(type) && !S_ISBLK(type))
    return -EINVAL;
  if (!file_readable(f))
    return -EBADF;
  return file_fadvise(f, (off_t)count, POSIX_FADV_WILLNEED);
}

int64_t sys_statfs(const char *pathname, void *buf)
{
	char *resolved __free(kfree) = kmalloc(VFS_PATH_MAX);
	if (!resolved)
		return -ENOMEM;
	struct ir0_statfs kst;
	int64_t rc;

	if (!process_get_current() || !pathname || !buf)
		return -EFAULT;

	rc = ir0_resolve_user_path(pathname, resolved, VFS_PATH_MAX);
	if (rc != 0)
		return rc;

	rc = vfs_statfs(resolved, &kst);
	if (rc != 0)
		return rc;
	if (copy_to_user(buf, &kst, sizeof(kst)) != 0)
		return -EFAULT;
	return 0;
}

int64_t sys_fstatfs(int fd, void *buf)
{
	struct file *f __free(fput) = fget(fd);
	struct ir0_statfs kst;
	int rc;

	if (!f || file_path(f)[0] != '/')
		return -EBADF;
	rc = vfs_statfs(file_path(f), &kst);
	if (rc != 0)
		return rc;
	return copy_to_user(buf, &kst, sizeof(kst)) != 0 ? -EFAULT : 0;
}
