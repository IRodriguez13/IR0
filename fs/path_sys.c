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

#include <ir0/process.h>
#include "fs_path_syscalls.h"
#include "fs_syscalls.h"
#include "syscalls_glue.h"
#include <config.h>
#include <ir0/chmod.h>
#include <ir0/copy_user.h>
#include <ir0/errno.h>
#include <ir0/fcntl.h>
#include <ir0/path.h>
#include <ir0/path_user.h>
#include <ir0/procfs.h>
#include <ir0/cred.h>
#include <ir0/ktm/klog.h>
#include <ir0/stat.h>
#include <ir0/utimens.h>
#include <ir0/vfs.h>
#include <ir0/statfs.h>
#include <ir0/syscall.h>
#include <ir0/memfd.h>
#include <ir0/kmem.h>
#include <stddef.h>
#include <string.h>

/* Linux strndup_user(.., PATH_MAX) for the mount(2) source and type. */
#define MOUNT_STRING_MAX 4096

static void process_cwd_ensure_absolute(process_t *proc)
{
  if (!proc)
    return;
  if (proc->cwd[0] == '/')
    return;
  strncpy(proc->cwd, "/", sizeof(proc->cwd) - 1);
  proc->cwd[sizeof(proc->cwd) - 1] = '\0';
}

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

/* sys_mount() after the source and type strings reached the kernel. */
static int64_t mount_strings(const char *dev_copy, const char *mountpoint,
                             const char *fstype, unsigned long flags)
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

  rc = ir0_resolve_user_path(mountpoint, mountpoint_resolved,
                             VFS_PATH_MAX,
                             process_get_current()->cwd, process_get_current()->root);
  if (rc != 0)
    return rc;
  mount_path = mountpoint_resolved;

  /* Linux remount via flags (mount(2) MS_REMOUNT, e.g. remount read-only). */
  if (flags & IR0_MS_REMOUNT)
    return vfs_remount(mount_path, flags);

  if (!dev_copy)
    return -EFAULT;

  mount_fstype = fstype && fstype[0] ? fstype : CONFIG_ROOT_FILESYSTEM;

  /* tmpfs / 9p accept pseudo device strings (none, mount_tag, …). */
  if (strcmp(mount_fstype, "tmpfs") == 0 &&
      (strcmp(dev_copy, "none") == 0 || strcmp(dev_copy, "tmpfs") == 0))
  {
    dev_is_pseudo = 1;
    dev_path = dev_copy;
  }
  else if (strcmp(mount_fstype, "9p") == 0 &&
           dev_copy[0] != '\0' && strchr(dev_copy, '/') == NULL)
  {
    /* QEMU virtio-9p mount_tag (e.g. ir0share, dennis). */
    dev_is_pseudo = 1;
    dev_path = dev_copy;
  }
  else if (strcmp(mount_fstype, "proc") == 0 && dev_copy[0] != '\0')
  {
    /* Linux: mount("proc", "/proc", "proc", …) — source string is not a path. */
    dev_is_pseudo = 1;
    dev_path = dev_copy;
  }
  else
  {
    rc = ir0_resolve_kpath_at(IR0_AT_FDCWD, dev_copy, dev_resolved,
                              VFS_PATH_MAX, process_get_current()->cwd,
                              process_get_current()->root);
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

  if (flags & IR0_MS_UNSUPPORTED)
    return -EINVAL;

  /* Validate device path unless pseudo device was allowed. */
  if (!dev_is_pseudo && (dev_path[0] != '/' || strlen(dev_path) >= VFS_PATH_MAX))
  {
    sys_write(STDERR_FILENO, "mount: invalid device path\n", 27);
    return -EINVAL;
  }

  /* Validate mountpoint path */
  if (mount_path[0] != '/' || strlen(mount_path) >= VFS_PATH_MAX)
  {
    sys_write(STDERR_FILENO, "mount: invalid mount point\n", 27);
    return -EINVAL;
  }

  /* Check if mountpoint exists and is a directory */
  stat_t st;
  if (vfs_stat(mount_path, &st) < 0)
  {
    sys_write(STDERR_FILENO, "mount: mount point does not exist\n", 34);
    return -ENOENT;
  }
  if (!S_ISDIR(st.st_mode))
  {
    sys_write(STDERR_FILENO, "mount: mount point is not a directory\n", 38);
    return -ENOTDIR;
  }
  rc = vfs_mount(dev_path, mount_path, mount_fstype);
  if (rc < 0)
  {
    /* Report specific error (skip noise for expected EBUSY remount attempts). */
    if (rc != -EBUSY)
    {
      sys_write(STDERR_FILENO, "mount: failed to mount ", 22);
      sys_write(STDERR_FILENO, mount_fstype, strlen(mount_fstype));
      sys_write(STDERR_FILENO, " filesystem\n", 12);
    }
    return rc;
  }

  if (flags & IR0_MS_RDONLY)
  {
    rc = vfs_remount(mount_path, IR0_MS_REMOUNT | IR0_MS_RDONLY);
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
  int64_t rc;

  (void)data;

  if (!process_get_current())
    return -ESRCH;

  rc = mount_copy_string(fstype, &fstype_k);
  if (rc != 0)
    return rc;
  rc = mount_copy_string(dev, &dev_k);
  if (rc == 0)
    rc = mount_strings(dev_k, mountpoint, fstype_k, flags);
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

  if (flags != 0)
    return -EINVAL;

  rc = ir0_resolve_user_path(target, target_resolved, VFS_PATH_MAX,
                             process_get_current()->cwd, process_get_current()->root);
  if (rc != 0)
    return rc;

  if (target_resolved[0] != '/' || strlen(target_resolved) >= VFS_PATH_MAX)
  {
    sys_write(STDERR_FILENO, "umount: invalid target path\n", 28);
    return -EINVAL;
  }

  stat_t st;
  if (vfs_stat(target_resolved, &st) < 0)
  {
    sys_write(STDERR_FILENO, "umount: target path does not exist\n", 35);
    return -ENOENT;
  }

  return vfs_umount(target_resolved);
}

int64_t sys_sync(void)
{
  klog_smoke("SYSTEM_SYNC_OK");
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
  fd_entry_t *fd_table;

  if (!process_get_current())
    return -ESRCH;
  if (fd < 0 || fd >= ir0_fd_span())
    return -EBADF;

  fd_table = get_process_fd_table();
  if (!fd_table || !fd_table[fd].in_use)
    return -EBADF;

  if (fd_table[fd].is_pipe || fd_table[fd].is_socket)
    return -EINVAL;

  if (fd_table[fd].is_devfs || fd_table[fd].is_memfd)
    return 0;

  return vfs_sync();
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

  rc = ir0_resolve_user_path(pathname, resolved, VFS_PATH_MAX,
                            process_get_current()->cwd, process_get_current()->root);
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

int64_t sys_chmod(const char *path, mode_t mode)
{
  if (!process_get_current() || !path)
    return -EFAULT;

  /* Resolve relative paths against cwd; absolute under chroot. */
  char *resolved __free(kfree) = kmalloc(VFS_PATH_MAX);
  if (!resolved)
    return -ENOMEM;
  const char *path_to_use = path;
  int rc;

  rc = ir0_resolve_user_path(path, resolved, VFS_PATH_MAX,
                             process_get_current()->cwd, process_get_current()->root);
  if (rc != 0)
    return rc;
  path_to_use = resolved;


  stat_t st;
  int sret = vfs_stat(path_to_use, &st);
  if (sret != 0)
    return sret;

  if (process_get_current()->euid != ROOT_UID && process_get_current()->euid != st.st_uid)
    return -EPERM;

  return chmod(path_to_use, mode);
}

int64_t sys_chown(const char *path, uid_t owner, gid_t group)
{
  char *resolved __free(kfree) = kmalloc(VFS_PATH_MAX);
  if (!resolved)
    return -ENOMEM;
  int rc;

  if (!process_get_current() || !path)
    return -EFAULT;

  rc = ir0_resolve_user_path(path, resolved, VFS_PATH_MAX,
                             process_get_current()->cwd, process_get_current()->root);
  if (rc != 0)
    return rc;

  /* vfs_chown() applies the Linux ownership rules. */
  return vfs_chown(resolved, owner, group);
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
  fd_entry_t *fd_table = get_process_fd_table();
  fd_entry_t *e;
  struct vfs_file *f;

  if (fd == IR0_AT_FDCWD)
    return -EPERM; /* the cwd: a directory */
  if (!fd_table || fd < 0 || fd >= ir0_fd_span() || !fd_table[fd].in_use)
    return -EBADF;
  e = &fd_table[fd];
  /* Pipes, sockets and the other anonymous files live on no mount here. */
  if (e->is_pipe || e->is_socket || e->is_epoll || e->is_memfd ||
      e->is_eventfd || e->is_timerfd || e->is_devfs || !e->vfs_file)
    return -EXDEV;
  f = (struct vfs_file *)e->vfs_file;
  if (f->inode)
    return vfs_link_inode(f->inode, new_resolved);
  return vfs_link(e->path, new_resolved);
}

/*
 * sys_linkat - linkat(2): give the file at @oldpath a second name. Without
 * AT_SYMLINK_FOLLOW a symlink is linked itself; with it a /proc/<pid>/fd/<n>
 * link of the caller names its open file. AT_EMPTY_PATH links the open
 * file @olddirfd and needs CAP_DAC_READ_SEARCH (root here); without it an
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
      if (!ir0_cred_is_root())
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
        (pid <= 0 || pid == process_get_current()->task.pid))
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

  rc = ir0_resolve_user_path(oldpath, old_resolved, VFS_PATH_MAX,
                             process_get_current()->cwd, process_get_current()->root);
  if (rc != 0)
    return rc;

  rc = ir0_resolve_user_path(newpath, new_resolved, VFS_PATH_MAX,
                             process_get_current()->cwd, process_get_current()->root);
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

  rc = ir0_resolve_user_path(pathname, resolved, VFS_PATH_MAX,
                             process_get_current()->cwd, process_get_current()->root);
  if (rc != 0)
    return rc;


  /*
   * Linux access(2): real uid/gid + supplementary groups, not effective
   * (access_override_creds()); AT_EACCESS is only on faccessat.
   */
  cred = *ir0_current_cred();
  cred.euid = cred.uid;
  cred.egid = cred.gid;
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
  if (rc != 0)
    return rc;


  /*
   * Linux faccessat(2): real IDs unless AT_EACCESS (then effective).
   * AT_SYMLINK_NOFOLLOW is accepted as a no-op (no symlink walk yet).
   */
  cred = *ir0_current_cred();
  if (!(flags & IR0_AT_EACCESS))
  {
    cred.euid = cred.uid;
    cred.egid = cred.gid;
  }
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

  rc = ir0_resolve_user_path(pathname, resolved, VFS_PATH_MAX,
                            process_get_current()->cwd, process_get_current()->root);
  if (rc != 0)
    return rc;

  return vfs_rmdir(resolved);
}

int64_t ir0_chdir_resolved(const char *pathname)
{
  int64_t ret;
  size_t len;
  char new_path[256];
  stat_t st;

  if (!process_get_current() || !pathname)
    return -EFAULT;

  /* The cwd is kept in process_t.cwd (256 bytes), not PATH_MAX. */
  len = strlen(pathname);
  if (len == 0)
    return -EINVAL;
  if (len >= sizeof(new_path))
    return -ENAMETOOLONG;

  /*
   * pathname is a kernel/host path (already chroot-mapped by sys_chdir,
   * or an open directory path from fchdir).
   */
  if (is_absolute_path(pathname))
  {
    if (normalize_path(pathname, new_path, sizeof(new_path)) != 0)
      return -ENAMETOOLONG;
  }
  else
  {
    if (join_paths(process_get_current()->cwd, pathname, new_path, sizeof(new_path)) != 0)
      return -ENAMETOOLONG;
  }

  /* chdir(2) follows a final symlink; the cwd is the directory reached. */
  ret = vfs_follow_symlinks(new_path, sizeof(new_path));
  if (ret < 0)
    return ret;
  ret = vfs_stat(new_path, &st);
  if (ret < 0)
    return ret;
  if (!S_ISDIR(st.st_mode))
    return -ENOTDIR;

  /* In Unix, entering a directory requires execute permission on that path. */
  ret = vfs_permission(new_path, ACCESS_EXEC, ir0_current_cred());
  if (ret != 0)
    return ret;

  strncpy(process_get_current()->cwd, new_path, sizeof(process_get_current()->cwd) - 1);
  process_get_current()->cwd[sizeof(process_get_current()->cwd) - 1] = '\0';
  process_cwd_ensure_absolute(process_get_current());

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

  rc = ir0_resolve_user_path(pathname, resolved, VFS_PATH_MAX,
                             process_get_current()->cwd, process_get_current()->root);
  if (rc != 0)
    return rc;


  return ir0_chdir_resolved(resolved);
}

int64_t sys_getcwd(char *buf, size_t size)
{
  char visible[256];
  size_t len;

  if (!process_get_current())
    return -ESRCH;

  process_cwd_ensure_absolute(process_get_current());
  if (process_get_current()->root[0] != '/')
  {
    strncpy(process_get_current()->root, "/", sizeof(process_get_current()->root) - 1);
    process_get_current()->root[sizeof(process_get_current()->root) - 1] = '\0';
  }

  if (ir0_path_getcwd_visible(process_get_current()->root, process_get_current()->cwd,
                              visible, sizeof(visible)) != 0)
    return -ENAMETOOLONG;

  /* Linux sys_getcwd(): too short is ERANGE before the copy can fault. */
  len = strlen(visible);
  if (len >= size)
    return -ERANGE;

  if (copy_to_user(buf, visible, len + 1) != 0)
    return -EFAULT;

  /* Linux sys_getcwd() returns the length including the NUL. */
  return (int64_t)(len + 1);
}

int64_t sys_chroot(const char *path)
{
  char *resolved __free(kfree) = kmalloc(VFS_PATH_MAX);
  if (!resolved)
    return -ENOMEM;
  stat_t st;
  int rc;
  int64_t ret;

  if (!process_get_current() || !path)
    return -EFAULT;

  if (!ir0_cred_is_root())
    return -EPERM;

  rc = ir0_resolve_user_path(path, resolved, VFS_PATH_MAX,
                             process_get_current()->cwd, process_get_current()->root);
  if (rc != 0)
    return rc;

  ret = vfs_stat(resolved, &st);
  if (ret < 0)
    return ret;
  if (!S_ISDIR(st.st_mode))
    return -ENOTDIR;

  /*
   * Linux: does not change cwd. Absolute paths after this use the new root.
   */
  strncpy(process_get_current()->root, resolved, sizeof(process_get_current()->root) - 1);
  process_get_current()->root[sizeof(process_get_current()->root) - 1] = '\0';
  return 0;
}

int64_t sys_utimensat(int dirfd, const char *pathname,
                      const struct timespec *times, int flags)
{
  char *resolved __free(kfree) = kmalloc(VFS_PATH_MAX);
  if (!resolved)
    return -ENOMEM;
  struct timespec ktimes[2];
  int rc;

  if (!process_get_current())
    return -EFAULT;

  /* futimens(fd, times): utimensat(fd, NULL, times, 0) on the open file. */
  if (!pathname)
  {
    fd_entry_t *slot;

    if (dirfd < 0 || dirfd >= ir0_fd_span())
      return -EBADF;
    slot = process_fd_table(process_get_current());
    if (!slot)
      return -EBADF;
    slot = &slot[dirfd];
    if (!slot->in_use || slot->path[0] == '\0')
      return -EBADF;
    if (strlen(slot->path) >= VFS_PATH_MAX)
      return -ENAMETOOLONG;
    strcpy(resolved, slot->path);
  }
  else
  {
    if (dirfd != IR0_AT_FDCWD)
      return -ENOSYS;

    rc = ir0_resolve_user_path(pathname, resolved, VFS_PATH_MAX,
                              process_get_current()->cwd, process_get_current()->root);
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

  rc = ir0_resolve_user_path(pathname, resolved, VFS_PATH_MAX,
                            process_get_current()->cwd, process_get_current()->root);
  if (rc != 0)
    return rc;

  return vfs_truncate(resolved, (size_t)length);
}

int64_t sys_ftruncate(int fd, off_t length)
{
  fd_entry_t *fd_table;
  const char *path;
  stat_t st;

  if (!process_get_current())
    return -ESRCH;
  if (length < 0)
    return -EINVAL;

  if (fd < 0 || fd >= ir0_fd_span())
    return -EBADF;

  fd_table = get_process_fd_table();
  if (!fd_table || !fd_table[fd].in_use)
    return -EBADF;

  /*
   * Linux do_ftruncate(): only a regular file open for writing; anything
   * else (read-only fd, pipe, socket, pseudo file, directory) is EINVAL.
   */
  if ((fd_table[fd].flags & IR0_O_ACCMODE) == IR0_O_RDONLY)
    return -EINVAL;

  if (fd_table[fd].is_memfd && fd_table[fd].vfs_file)
    return ir0_memfd_ftruncate((struct ir0_memfd *)fd_table[fd].vfs_file,
			       (size_t)length);

  if (fd_table[fd].is_pipe || fd_table[fd].is_socket)
    return -EINVAL;

  if (fd <= 2 && !fd_table[fd].vfs_file && !fd_table[fd].is_devfs)
    return -EINVAL;

  path = fd_table[fd].path;
  if (!fd_table[fd].vfs_file || !path || path[0] != '/')
    return -EBADF;

  if (vfs_fstat((struct vfs_file *)fd_table[fd].vfs_file, &st) != 0)
    return -EBADF;

  if (!S_ISREG(st.st_mode))
    return -EINVAL;

  return vfs_ftruncate((struct vfs_file *)fd_table[fd].vfs_file,
                       (size_t)length);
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

	rc = ir0_resolve_user_path(pathname, resolved, VFS_PATH_MAX,
				   process_get_current()->cwd, process_get_current()->root);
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
	fd_entry_t *fd_table;
	struct ir0_statfs kst;
	const char *path;
	int rc;

	if (!process_get_current() || !buf)
		return -EFAULT;
	if (fd < 0 || fd >= ir0_fd_span())
		return -EBADF;

	fd_table = get_process_fd_table();
	if (!fd_table || !fd_table[fd].in_use)
		return -EBADF;

	path = fd_table[fd].path;
	if (!path || path[0] != '/')
		return -EBADF;

	rc = vfs_statfs(path, &kst);
	if (rc != 0)
		return rc;
	if (copy_to_user(buf, &kst, sizeof(kst)) != 0)
		return -EFAULT;
	return 0;
}
