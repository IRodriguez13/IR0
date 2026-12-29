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
#include <ir0/time_user.h>
#include <ir0/errno.h>
#include <ir0/fcntl.h>
#include <ir0/path.h>
#include <ir0/path_user.h>
#include <ir0/fs_struct.h>
#include <ir0/procfs.h>
#include <ir0/cred.h>
#include <ir0/stat.h>
#include <ir0/user_namespace.h>
#include <ir0/utimens.h>
#include <ir0/vfs.h>
#include <ir0/dcache.h>
#include <ir0/fsnotify.h>
#include "vfs_internal.h"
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

/*
 * Linux do_loopback(): @target shows the directory or file @source names,
 * and with MS_REC the mounts below it.
 */
static int64_t mount_bind(const char *source, const char *target,
                          unsigned long flags)
{
  char *name __free(putname) = __getname();
  struct path src;
  struct path dst;
  struct inode *ns;
  int rc;

  if (!name)
    return -ENOMEM;
  if (!may_mount())
    return -EPERM;
  rc = filename_lookup(TASK_PATH, target, LOOKUP_FOLLOW | LOOKUP_PERM, &dst);
  if (rc != 0)
    return rc;
  rc = filename_lookup(TASK_PATH, source, LOOKUP_PERM, &src);
  if (rc == 0 && S_ISLNK(src.dentry->d_inode->i_mode))
  {
    /* A magic link: what it names is no path. None is too deep for a name. */
    rc = d_absolute_path(&src, name, VFS_PATH_MAX) < 0
             ? 1 : proc_ns_link_inode(name, &ns);
    if (rc == 0)
    {
      rc = S_ISDIR(dst.dentry->d_inode->i_mode) ? -ENOTDIR
                                                : ns_bind_mount(ns, target);
      iput(ns);
      path_put(&src);
      path_put(&dst);
      return rc;
    }
    path_put(&src);
    if (rc == 1)
      rc = filename_lookup(TASK_PATH, source, LOOKUP_FOLLOW | LOOKUP_PERM, &src);
  }
  /* Linux graft_tree(): a directory only on a directory. */
  if (rc == 0 && S_ISDIR(src.dentry->d_inode->i_mode) !=
                     S_ISDIR(dst.dentry->d_inode->i_mode))
    rc = -ENOTDIR;
  path_put(&src);
  path_put(&dst);
  return rc != 0 ? rc : vfs_bind_mount(source, target, flags & IR0_MS_REC);
}

/* sys_mount() after the source and type strings reached the kernel. */
static int64_t mount_strings(const char *dev_copy, const char *mountpoint,
                             const char *fstype, unsigned long flags,
                             const char *data)
{
  char *mount_path __free(putname) = __getname();
  const char *mount_fstype;
  struct path at;
  long len;
  int rc;

  if (!mount_path)
    return -ENOMEM;
  if (!mountpoint)
    return -EFAULT;
  len = copy_path_from_user(mount_path, mountpoint, IR0_PATH_MAX);
  if (len <= 0)
    return len < 0 ? len : -ENOENT;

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
    return vfs_move_mount(dev_copy, mount_path);
  }

  if (!dev_copy)
    return -EFAULT;

  mount_fstype = fstype && fstype[0] ? fstype : CONFIG_ROOT_FILESYSTEM;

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

  /* A mountpoint is a directory. */
  rc = filename_lookup(TASK_PATH, mount_path, LOOKUP_FOLLOW | LOOKUP_PERM, &at);
  if (rc == 0 && !S_ISDIR(at.dentry->d_inode->i_mode))
    rc = -ENOTDIR;
  path_put(&at);
  if (rc != 0)
    return rc;
  /* Without a disk the source is any string, not a path (Linux). */
  rc = vfs_mount(dev_copy, mount_path, mount_fstype, data);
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
  struct user_name un;
  int rc;

  if (!process_get_current())
    return -ESRCH;
  if (!target)
    return -EFAULT;

  if (flags & ~(IR0_MNT_FORCE | IR0_MNT_DETACH | IR0_MNT_EXPIRE | IR0_UMOUNT_NOFOLLOW))
    return -EINVAL;
  if ((flags & IR0_MNT_EXPIRE) && (flags & (IR0_MNT_FORCE | IR0_MNT_DETACH)))
    return -EINVAL;

  rc = user_name_get(IR0_AT_FDCWD, target, 0, &un);
  if (rc == 0)
    rc = vfs_umount(un.name, flags);
  user_name_put(&un);
  return rc;
}

int64_t sys_sync(void)
{
  return vfs_sync();
}

/*
 * fsync(2)/fdatasync(2).
 *
 * vfs_fsync(): the file, and all that waits for its disk. Descriptors with no
 * backing store (pseudo-fs, devfs, memfd) have nothing to write back: 0;
 * pipes and sockets return -EINVAL, as Linux does for special files that do
 * not support synchronization (fsync(2) ERRORS).
 */
int64_t sys_fsync(int fd)
{
  struct file *f __free(fput) = fget(fd);

  if (!f || (f->flags & IR0_O_PATH))
    return -EBADF;
  return f->op->fsync ? f->op->fsync(f) : -EINVAL;
}

/* syncfs(2): the file system @fd is in. One without a disk has nothing to write. */
int64_t sys_syncfs(int fd)
{
  struct file *f __free(fput) = fget(fd);

  if (!f || (f->flags & IR0_O_PATH))
    return -EBADF;
  return f->op->type == FILE_VFS ? vfs_syncfs(f->private_data) : 0;
}

int64_t sys_fdatasync(int fd)
{
  return sys_fsync(fd);
}

int64_t sys_mkdir(const char *pathname, mode_t mode)
{
  return sys_mkdirat(IR0_AT_FDCWD, pathname, mode);
}

int64_t sys_mkdirat(int dirfd, const char *pathname, mode_t mode)
{
  struct user_name un;
  int rc = user_name_get(dirfd, pathname, 0, &un);

  if (rc == 0)
    rc = vfs_mkdir(un.dir, un.name, (int)mode);
  user_name_put(&un);
  return rc;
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
 * /proc/<pid>/fd/<n> magic link): the file itself gets the name @new, even one
 * with no name left (an O_TMPFILE file).
 */
static int64_t linkat_open_file(int fd, const struct user_name *new)
{
  struct file *file __free(fput) = NULL;
  struct inode *inode;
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
  inode = f->inode || !f->f_dentry ? f->inode : f->f_dentry->d_inode;
  return vfs_link_inode(inode, new->dir, new->name);
}

/* The caller's descriptor that the magic link @link stands for, or -1. */
static int magic_link_fd(const struct path *link)
{
  char *name __free(putname) = __getname();
  pid_t pid;
  int fd;

  /* Linux proc_fd_link(): the magic link is the open file. */
  if (!name || !S_ISLNK(link->dentry->d_inode->i_mode) ||
      d_absolute_path(link, name, VFS_PATH_MAX) < 0 ||
      proc_fd_link_parse(name, &pid, &fd) != 0 ||
      (pid > 0 && pid != process_get_current()->tgid))
    return -1;
  return fd;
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
  const int empty = flags & LINKAT_AT_EMPTY_PATH ? IR0_AT_EMPTY_PATH : 0;
  struct user_name old;
  struct user_name new = { 0 };
  struct path file = { 0 };
  int64_t rc;
  int fd = -1;

  if (!process_get_current())
    return -ESRCH;
  if (flags & ~(LINKAT_AT_SYMLINK_FOLLOW | LINKAT_AT_EMPTY_PATH))
    return -EINVAL;

  rc = user_name_get(olddirfd, oldpath, empty, &old);
  if (empty && old.name && old.name[0] == '\0' && (rc == 0 || rc == -EBADF))
  {
    rc = capable(CAP_DAC_READ_SEARCH) ? user_name_get(newdirfd, newpath, 0, &new)
                                      : -ENOENT;
    if (rc == 0)
      rc = linkat_open_file(olddirfd, &new);
    user_name_put(&new);
    user_name_put(&old);
    return rc;
  }
  if (rc == 0)
    rc = filename_lookup(old.dir, old.name, LOOKUP_PERM, &file);
  if (rc == 0 && (flags & LINKAT_AT_SYMLINK_FOLLOW))
  {
    fd = magic_link_fd(&file);
    path_put(&file);
    if (fd < 0)
      rc = filename_lookup(old.dir, old.name, LOOKUP_PERM | LOOKUP_FOLLOW,
                           &file);
  }
  if (rc == 0)
    rc = user_name_get(newdirfd, newpath, 0, &new);
  if (rc == 0 && fd >= 0)
    rc = linkat_open_file(fd, &new);
  else if (rc == 0)
    rc = vfs_link_inode(file.dentry->d_inode, new.dir, new.name);
  if (rc == 0 && fd < 0)
    fsnotify_dentry(file.dentry, IN_ATTRIB);
  path_put(&file);
  user_name_put(&new);
  user_name_put(&old);
  return rc;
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
  return sys_renameat(IR0_AT_FDCWD, oldpath, IR0_AT_FDCWD, newpath);
}

/**
 * sys_access - Check file access (POSIX)
 * @pathname: Path to check
 * @mode: F_OK, R_OK, W_OK, X_OK
 *
 * Returns: 0 if accessible, negative error code on failure
 */
/* access(2) of @pathname with Linux @mode (R_OK, W_OK, X_OK). */
static int64_t access_check(int dirfd, const char *pathname, int mode, int flags,
                            const struct ir0_task_cred *cred)
{
  struct path file;
  int access = 0;
  int64_t rc;

  if (mode & ~7)
    return -EINVAL;
  if (mode & 4)
    access |= ACCESS_READ;
  if (mode & 2)
    access |= ACCESS_WRITE;
  if (mode & 1)
    access |= ACCESS_EXEC;
  rc = user_path_at(dirfd, pathname, flags, &file);
  if (rc == 0)
    rc = vfs_permission(&file, access, cred);
  path_put(&file);
  return rc;
}

/* The last symlink is followed (a link to nothing is ENOENT). */
int64_t sys_access(const char *pathname, int mode)
{
  return sys_faccessat2(IR0_AT_FDCWD, pathname, mode, 0);
}

int64_t sys_faccessat2(int dirfd, const char *pathname, int mode, int flags)
{
  struct ir0_task_cred cred;

  if (!process_get_current() || !pathname)
    return -EFAULT;
  if (flags & ~(IR0_AT_EACCESS | IR0_AT_SYMLINK_NOFOLLOW))
    return -EINVAL;
  /* Linux faccessat(2): real IDs unless AT_EACCESS (then effective). */
  if (flags & IR0_AT_EACCESS)
    cred = *ir0_current_cred();
  else
    access_override_creds(&cred);
  return access_check(dirfd, pathname, mode, flags & IR0_AT_SYMLINK_NOFOLLOW,
                      &cred);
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
  return sys_unlinkat(IR0_AT_FDCWD, pathname, AT_REMOVEDIR);
}

/*
 * A directory for the cwd or the root: a final symlink is followed, and
 * entering it needs search (exec) permission (Linux set_fs_pwd() callers).
 */
static int64_t dir_path_at(const char *pathname, struct path *out)
{
  int64_t ret = user_path_at(IR0_AT_FDCWD, pathname, 0, out);

  if (ret == 0 && !S_ISDIR(out->dentry->d_inode->i_mode))
    ret = -ENOTDIR;
  if (ret == 0)
    ret = vfs_permission(out, ACCESS_EXEC, ir0_current_cred());
  return ret;
}

int64_t sys_chdir(const char *pathname)
{
  struct path dir;
  int64_t ret = dir_path_at(pathname, &dir);

  if (ret == 0)
    set_fs_pwd(&dir);
  path_put(&dir);
  return ret;
}

/* Linux sys_getcwd(): the name of the pwd reference, below the root. */
int64_t sys_getcwd(char *buf, size_t size)
{
  char *page __free(putname) = __getname();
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
  struct path root;
  int64_t ret = dir_path_at(path, &root);

  if (ret == 0 && !ns_capable(current_user_ns(), CAP_SYS_CHROOT))
    ret = -EPERM;
  /* Linux: does not change cwd. Absolute paths after this use the new root. */
  if (ret == 0)
    set_fs_root(&root);
  path_put(&root);
  return ret;
}

int64_t sys_pivot_root(const char *new_root, const char *put_old)
{
  struct user_name new;
  struct user_name old = { 0 };
  int64_t ret;

  if (!process_get_current() || !new_root || !put_old)
    return -EFAULT;
  ret = user_name_get(IR0_AT_FDCWD, new_root, 0, &new);
  if (ret == 0)
    ret = user_name_get(IR0_AT_FDCWD, put_old, 0, &old);
  if (ret == 0)
    ret = vfs_pivot_root(new.name, old.name);
  user_name_put(&old);
  user_name_put(&new);
  return ret;
}

int64_t sys_utimensat(int dirfd, const char *pathname,
                      const struct timespec *times, int flags)
{
  struct file *f __free(fput) = NULL;
  struct timespec ktimes[2];
  struct path file;
  int64_t rc;

  if (!process_get_current())
    return -EFAULT;
  if (flags & ~(IR0_AT_SYMLINK_NOFOLLOW | IR0_AT_EMPTY_PATH))
    return -EINVAL;
  if (times && get_utimens64(ktimes, times) != 0)
    return -EFAULT;
  /*
   * futimens(fd, times) is utimensat(fd, NULL, times, 0): the file of @dirfd,
   * an O_PATH one too.
   */
  if (pathname)
  {
    rc = user_path_at(dirfd, pathname, flags, &file);
  }
  else
  {
    f = dirfd == IR0_AT_FDCWD ? NULL : fget(dirfd);
    memset(&file, 0, sizeof(file));
    rc = f ? file_get_path(f, &file) : -EBADF;
  }
  if (rc == 0)
    rc = vfs_utimens(&file, times ? ktimes : NULL);
  path_put(&file);
  return rc;
}

/* unlink(2) is unlinkat(AT_FDCWD, path, 0): one path, one permission check. */
int64_t sys_unlink(const char *pathname)
{
  return sys_unlinkat(IR0_AT_FDCWD, pathname, 0);
}

int64_t sys_truncate(const char *pathname, off_t length)
{
  struct path file;
  int64_t rc;

  if (!process_get_current() || !pathname)
    return -EFAULT;
  if (length < 0)
    return -EINVAL;
  rc = user_path_at(IR0_AT_FDCWD, pathname, 0, &file);
  if (rc == 0)
    rc = vfs_truncate(&file, (size_t)length);
  path_put(&file);
  return rc;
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

int64_t user_statfs(const char *pathname, struct ir0_statfs *st)
{
	struct path file;
	int64_t rc = user_path_at(IR0_AT_FDCWD, pathname, 0, &file);

	if (rc == 0)
		rc = vfs_statfs(&file, st);
	path_put(&file);
	return rc;
}

int64_t fd_statfs(int fd, struct ir0_statfs *st)
{
	struct file *f __free(fput) = fget(fd);
	struct vfs_file *vf = f ? file_vfs(f) : NULL;
	struct path file = { 0 };
	int64_t rc = f ? 0 : -EBADF;

	/* An O_TMPFILE file has a mount, if no place on it. */
	if (vf && vf->f_mnt)
		file.mnt = mntget(vf->f_mnt);
	else if (f)
		rc = file_get_path(f, &file);
	if (rc == 0)
		rc = vfs_statfs(&file, st);
	path_put(&file);
	return rc;
}

int64_t sys_statfs(const char *pathname, void *buf)
{
	struct ir0_statfs st;
	int64_t rc = user_statfs(pathname, &st);

	if (rc != 0)
		return rc;
	return copy_to_user(buf, &st, sizeof(st)) != 0 ? -EFAULT : 0;
}

int64_t sys_fstatfs(int fd, void *buf)
{
	struct ir0_statfs st;
	int64_t rc = fd_statfs(fd, &st);

	if (rc != 0)
		return rc;
	return copy_to_user(buf, &st, sizeof(st)) != 0 ? -EFAULT : 0;
}
