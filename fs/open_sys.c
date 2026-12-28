/* SPDX-License-Identifier: GPL-3.0-only */
/**
 * IR0 Kernel — Core system software
 * Copyright (C) 2026  Iván Rodriguez
 *
 * File: open_sys.c
 * Description: open/openat/mknod and path-resolution syscalls.
 */

#include "fs_syscalls_internal.h"
#include <ir0/capability.h>
#include <ir0/cpu.h>
#include <ir0/file.h>
#include <ir0/kmem.h>
#include <ir0/shmem.h>
#include "pipe_file.h"


/* The directory @dirfd names, as a resolved name (Linux path_init()). */
static int fs_dirfd_base_path(int dirfd, char *base, size_t base_sz)
{
  struct file *f __free(fput) = fget(dirfd);
  const char *path;
  stat_t st;

  if (!f)
    return -EBADF;
  path = file_path(f);
  if (path[0] != '/')
    return -ENOTDIR;
  if (vfs_stat(path, &st) != 0 || !S_ISDIR(st.st_mode))
    return -ENOTDIR;
  if (strlen(path) >= base_sz)
    return -ENAMETOOLONG;
  strcpy(base, path);
  return 0;
}

int ir0_user_name_at(int dirfd, const char *user_path, char *name, size_t size)
{
  char *path __free(kfree) = kmalloc(VFS_PATH_MAX);
  if (!path)
    return -ENOMEM;
  char *dir __free(kfree) = NULL;
  long len;
  int rc;

  if (!process_get_current())
    return -ESRCH;
  if (!user_path)
    return -EFAULT;
  len = copy_path_from_user(path, user_path, IR0_PATH_MAX);
  if (len < 0)
    return (int)len;
  if (path[0] == '\0')
    return -ENOENT;
  if (path[0] != '/' && dirfd != IR0_AT_FDCWD)
  {
    /* A dirfd may be outside the jail (Linux openat through an outside fd). */
    dir = kmalloc(VFS_PATH_MAX);
    if (!dir)
      return -ENOMEM;
    rc = fs_dirfd_base_path(dirfd, dir, VFS_PATH_MAX);
    if (rc != 0)
      return rc;
  }
  return ir0_name_at(dir, path, name, size);
}

int ir0_resolve_path_at(int dirfd, const char *user_path, char *resolved,
                        size_t resolved_sz)
{
  char *name __free(kfree) = kmalloc(VFS_PATH_MAX);
  if (!name)
    return -ENOMEM;
  int rc;

  if (!resolved || resolved_sz == 0)
    return -EFAULT;
  rc = ir0_user_name_at(dirfd, user_path, name, VFS_PATH_MAX);
  if (rc == 0)
    rc = ir0_resolve_name(name, resolved, resolved_sz);
  return rc ? rc : ir0_path_walk_search(resolved);
}

/*
 * Linux fifo_open(): a blocking reader waits for a writer and a writer for
 * a reader, one that may have opened and closed already (@seen is the
 * partner count before this open took its end).
 */
static int fifo_open_wait_peer(pipe_t *pipe, int end, int ir0_flags,
                               unsigned int seen)
{
  int nonblock = (ir0_flags & IR0_O_NONBLOCK) != 0;

  for (;;)
  {
    if (pipe_named_peer_is_open(pipe, end) ||
        pipe_partner_count(pipe, end) != seen)
      return 0;

    if (nonblock)
    {
      /*
       * Linux fifo(7): O_WRONLY|O_NONBLOCK with no reader → ENXIO.
       * O_RDONLY|O_NONBLOCK opens immediately (EOF on read until writer).
       */
      if (end == 1)
        return -ENXIO;
      return 0;
    }

    if (signal_pending(process_get_current()))
      return -EINTR;

    {
      int64_t sleep_ret = syscall_sleep_ms_locked(20);

      if (sleep_ret < 0)
        return (int)sleep_ret;
    }
  }
}

/*
 * open(2) of FIFO inode @inode: an end of its pipe (Linux fifo_open()).
 * The descriptor appears only once the open is complete, so a task that
 * dies waiting for its partner has no half-made descriptor.
 */
static int64_t open_fifo_fd(const char *path, struct inode *inode,
                            int ir0_flags)
{
  struct file *f;
  pipe_t *pipe;
  unsigned int seen;
  int accmode = ir0_flags & O_ACCMODE;
  int end = accmode == O_WRONLY ? 1 : 0;
  int fd;

  if (accmode != O_WRONLY && accmode != O_RDONLY && accmode != O_RDWR)
    return -EINVAL;
  pipe = pipe_fifo_get(inode);
  if (!pipe)
    return -ENOMEM;
  seen = pipe_partner_count(pipe, end);
  f = pipe_file_alloc(pipe, ir0_flags, path);
  pipe_wait_leave(pipe);
  if (!f)
    return -ENOMEM;
  fd = fifo_open_wait_peer(pipe, end, ir0_flags, seen);
  if (fd == 0)
    fd = fd_install_file(f, ir0_flags);
  if (fd < 0)
    fput(f);
  return fd;
}

/* The permissions open(2) with @flags needs (Linux ACC_MODE()). */
static int open_access_mask(int flags)
{
  int accmode = flags & O_ACCMODE;
  int access = 0;

  if (accmode == O_RDONLY || accmode == O_RDWR)
    access |= ACCESS_READ;
  if (accmode == O_WRONLY || accmode == O_RDWR)
    access |= ACCESS_WRITE;
  return access;
}

/* open(2) of device @node under the name @path. */
static int64_t open_devfs_node_fd(const char *path, devfs_node_t *node,
                                  int ir0_flags)
{
  struct file *f;
  int fd;
  int ret;

  ret = devfs_file_open(path, node, ir0_flags, &f);
  if (ret < 0)
    return ret;
  fd = fd_install_file(f, ir0_flags);
  if (fd < 0)
    fput(f);
  return fd;
}

/*
 * open(2) of /proc/<pid>/fd/<n> (Linux proc_fd_link(), a magic link): the
 * open file itself, not the name its link shows. A pipe or FIFO gets a new
 * end of the same pipe (fifo_open() on the pipe inode), a device a new open
 * of the same driver, a memfd a new open file of its memory; a socket or
 * another anonymous file is ENXIO. A file with a name returns 1: the
 * caller follows the name, which reaches the same inode. Who may use
 * another task's links is proc_access_path()'s (ptrace_may_access()), as for
 * readlink.
 */
static int64_t open_proc_fd_link(const char *path, int ir0_flags)
{
  process_t *proc __free(put_task) = NULL;
  struct file *target __free(fput) = NULL;
  devfs_node_t *node;
  struct file *f;
  stat_t st;
  pid_t pid;
  int fd;
  int n;

  if (proc_fd_link_parse(path, &pid, &n) != 0)
    return 1;
  if (proc_access_path(path) != 0)
    return -EACCES;
  if (pid > 0)
  {
    proc = find_get_task_by_pid(pid);
    target = proc ? fget_task(proc, n) : NULL;
  }
  else
    target = fget(n);
  if (!target)
    return -ENOENT;

  switch (file_type(target))
  {
  case FILE_VFS:
  case FILE_NSFS: /* proc_ns_link_open() */
    return 1;
  case FILE_PIPE:
    f = pipe_file_alloc(target->private_data, ir0_flags, file_path(target));
    if (!f)
      return -ENOMEM;
    fd = fd_install_file(f, ir0_flags);
    if (fd < 0)
      fput(f);
    return fd;
  case FILE_SHMEM:
    /* A memfd: the same memory, in the mode asked for (O_TRUNC empties it). */
    f = shmem_file_reopen(target, ir0_flags);
    if (!f)
      return -ENXIO;
    if ((ir0_flags & IR0_O_TRUNC) && (ir0_flags & IR0_O_ACCMODE) != IR0_O_RDONLY)
    {
      int rc = shmem_truncate(f, 0);

      if (rc != 0)
      {
        fput(f);
        return rc;
      }
    }
    fd = fd_install_file(f, ir0_flags);
    if (fd < 0)
      fput(f);
    return fd;
  case FILE_DEVFS:
    node = target->dev_node;
    break;
  default:
    return -ENXIO;
  }
  if (!node)
    return 1;
  {
    char *dpath __free(kfree) = kmalloc(VFS_PATH_MAX);
    if (!dpath)
      return -ENOMEM;

    /* The permissions of the device node, as open(2) of /dev checks. */
    snprintf(dpath, VFS_PATH_MAX, "/dev/%s", node->entry.name);
    if (vfs_stat(dpath, &st) == 0 &&
        inode_permission(dpath, ir0_current_cred(), &st, open_access_mask(ir0_flags)) != 0)
      return -EACCES;
    return open_devfs_node_fd(dpath, node, ir0_flags);
  }
}

/*
 * Follow the symlinks of @path one at a time, the last one included, so a
 * magic link on the way (/dev/stdin -> /proc/self/fd/0) opens its file.
 * Returns 1 with @path resolved when none is magic, a descriptor, or an
 * error.
 */
static int64_t open_follow_links(char *path, size_t size, int ir0_flags)
{
  char *target __free(kfree) = kmalloc(VFS_PATH_MAX);
  if (!target)
    return -ENOMEM;
  char *dir __free(kfree) = kmalloc(VFS_PATH_MAX);
  if (!dir)
    return -ENOMEM;
  int hops;

  for (hops = 0; hops <= VFS_MAXSYMLINKS; hops++)
  {
    stat_t st;
    int64_t ret;
    int len;

    vfs_resolve_dirs(path, dir, VFS_PATH_MAX);
    strncpy(path, dir, size - 1);
    path[size - 1] = '\0';
    ret = open_proc_fd_link(path, ir0_flags);
    if (ret == 1)
      ret = proc_ns_link_open(path, ir0_flags);
    if (ret != 1)
      return ret;
    if (vfs_stat(path, &st) != 0 || !S_ISLNK(st.st_mode))
      return 1;
    len = vfs_readlink(path, target, VFS_PATH_MAX);
    if (len < 0)
      return len;
    if ((size_t)len >= VFS_PATH_MAX)
      return -ENAMETOOLONG;
    target[len] = '\0';
    if (get_parent_path(path, dir, VFS_PATH_MAX) != 0)
      return -ENAMETOOLONG;
    ret = ir0_resolve_kpath_at(dir, target, path, size);
    if (ret != 0)
      return ret;
  }
  return -ELOOP;
}

/*
 * Descriptor @fd, reserved, names the open file @vf: the result @ret of the
 * open(2) that made it, or that one's error.
 */
static int64_t open_vfs_install(int fd, int ret, struct vfs_file *vf,
                                int ir0_flags)
{
  struct file *f = ret == 0 ? file_from_vfs(vf, ir0_flags) : NULL;

  if (!f)
  {
    put_unused_fd(fd);
    return ret ? ret : -ENOMEM;
  }
  fd_install(fd, f);
  return fd;
}

/*
 * open(2) O_TMPFILE (Linux build_open_flags(), do_tmpfile()): O_TMPFILE
 * carries O_DIRECTORY and takes no O_CREAT; the file must be writable.
 * The descriptor is a regular file: it keeps neither flag.
 */
static int64_t open_tmpfile_fd(const char *dir, int ir0_flags, mode_t mode)
{
  struct vfs_file *vfs_file = NULL;
  int accmode = ir0_flags & O_ACCMODE;
  int ret;
  int fd;

  if (!(ir0_flags & IR0_O_DIRECTORY) || (ir0_flags & IR0_O_CREAT) ||
      (accmode != O_WRONLY && accmode != O_RDWR))
    return -EINVAL;
  ir0_flags &= ~(IR0_O_TMPFILE | IR0_O_DIRECTORY);
  fd = get_unused_fd_flags(0, ir0_flags);
  if (fd < 0)
    return fd;
  ret = vfs_tmpfile(dir, ir0_flags, mode, &vfs_file);
  return open_vfs_install(fd, ret, vfs_file, ir0_flags);
}

/* One walk of @path_to_use; ESTALE when the name changed type meanwhile. */
static int64_t open_resolved_once(char *path_to_use, int ir0_flags,
                                  mode_t mode)
{
  int flags;
  int64_t open_ret;
  int path_rc;
  int fd;
  struct vfs_file *vfs_file = NULL;
  int ret;

  if (!path_to_use || path_to_use[0] != '/')
    return -EINVAL;

  flags = ir0_flags;
  if (flags & IR0_O_TMPFILE)
    return open_tmpfile_fd(path_to_use, flags, mode);

  /*
   * open(2) O_NOFOLLOW: a symlink as the last component is ELOOP, unless
   * O_PATH names the link itself (Linux do_o_path()).
   */
  if (ir0_flags & IR0_O_NOFOLLOW)
  {
    stat_t lst;

    if (!(ir0_flags & IR0_O_PATH) && vfs_stat(path_to_use, &lst) == 0 &&
        S_ISLNK(lst.st_mode))
      return -ELOOP;
  }
  else
  {
    open_ret = open_follow_links(path_to_use, VFS_PATH_MAX, ir0_flags);
    if (open_ret != 1)
      return open_ret;
    path_rc = vfs_follow_symlinks(path_to_use, VFS_PATH_MAX);
    if (path_rc != 0)
      return path_rc;
  }

  /*
   * A special file is an inode of its filesystem (Linux init_special_inode):
   * a FIFO opens an end of its pipe, a device node the devfs node owning
   * its (major,minor), so the fd behaves exactly like the one from /dev,
   * and a socket cannot be opened. A file with an open of its own (nsfs)
   * gives its descriptor. O_PATH opens none of them, only names.
   */
  {
    struct inode *node = NULL;
    stat_t sst;

    if (!(ir0_flags & IR0_O_PATH) &&
        vfs_lookup_inode(path_to_use, &node) == 0 && node &&
        ((!S_ISREG(node->i_mode) && !S_ISDIR(node->i_mode)) ||
         node->i_sb->io_op->open_fd))
    {
      int64_t drc = inode_stat(node, &sst);

      /*
       * Linux do_open(): O_DIRECTORY on a non-directory is ENOTDIR from
       * the lookup, before a FIFO open waits for its other end.
       */
      if (drc == 0 && (ir0_flags & IR0_O_DIRECTORY))
        drc = -ENOTDIR;
      if (drc == 0 && (ir0_flags & IR0_O_CREAT) && (ir0_flags & IR0_O_EXCL))
        drc = -EEXIST;
      if (drc == 0 && S_ISSOCK(sst.st_mode))
        drc = -ENXIO;
      if (drc == 0)
        drc = inode_permission(path_to_use, ir0_current_cred(), &sst,
                               open_access_mask(ir0_flags));
      if (drc == 0 && node->i_sb->io_op->open_fd)
      {
        drc = node->i_sb->io_op->open_fd(node, ir0_flags);
        iput(node);
        return drc;
      }
      if (drc == 0 && S_ISFIFO(sst.st_mode))
      {
        drc = open_fifo_fd(path_to_use, node, ir0_flags);
        iput(node);
        return drc;
      }
      iput(node);
      if (drc != 0)
        return drc;
      if (S_ISCHR(sst.st_mode) || S_ISBLK(sst.st_mode))
      {
        devfs_node_t *dn = devfs_find_node_by_rdev((uint32_t)sst.st_rdev,
                                                   sst.st_mode);

        if (!dn)
          return -ENXIO;
        return open_devfs_node_fd(path_to_use, dn, ir0_flags);
      }
    }
    else
    {
      iput(node);
    }
  }

  fd = get_unused_fd_flags(0, flags);
  if (fd < 0)
    return fd;
  ret = vfs_open(path_to_use, flags, mode, &vfs_file);
  return open_vfs_install(fd, ret, vfs_file, flags);
}

static int64_t sys_open_vfs_resolved(char *path_to_use, int ir0_flags,
                                     mode_t mode)
{
  size_t len = strlen(path_to_use);
  stat_t st;
  int64_t ret;
  int tries = 0;

  /* "name/" opens a directory: ENOTDIR for anything else, EISDIR to create. */
  if (len > 1 && path_to_use[len - 1] == '/')
  {
    if (ir0_flags & IR0_O_CREAT)
      return -EISDIR;
    ret = vfs_stat(path_to_use, &st);
    if (ret != 0)
      return ret;
  }
  do
    ret = open_resolved_once(path_to_use, ir0_flags, mode);
  while (ret == -ESTALE && ++tries < VFS_MAXSYMLINKS);
  return ret;
}

int64_t file_open_fd(const char *kpath, int flags)
{
  char *path __free(kfree) = kmalloc(VFS_PATH_MAX);
  int ir0_flags;

  if (!path)
    return -ENOMEM;
  if (!kpath || strlen(kpath) >= VFS_PATH_MAX)
    return -ENAMETOOLONG;
  strcpy(path, kpath);
  ir0_flags = linux_open_flags_to_ir0(flags);
  if (!ir0_open_flags_ok_for_vfs(ir0_flags))
    return -EINVAL;
  return sys_open_vfs_resolved(path, ir0_flags, 0);
}

/* Open file and return file descriptor */
int64_t sys_open(const char *pathname, int flags, mode_t mode)
{
  /* Linux force_o_largefile(): every open is large on 64-bit. */
  flags |= (int)LINUX_O_LARGEFILE;
  char *path_copy __free(kfree) = kmalloc(VFS_PATH_MAX);
  if (!path_copy)
    return -ENOMEM;
  char *resolved_path __free(kfree) = kmalloc(VFS_PATH_MAX);
  if (!resolved_path)
    return -ENOMEM;
  int ir0_flags;
  long len;
  int path_rc;

  if (!process_get_current())
    return -ESRCH;
  if (!pathname)
    return -EFAULT;

  len = copy_path_from_user(path_copy, pathname, IR0_PATH_MAX);
  if (len < 0)
    return len;

  if (len == 0)
    return -ENOENT;

  ir0_flags = linux_open_flags_to_ir0(flags);
  ir0_open_flags_log_translation(flags, ir0_flags);
  if (!ir0_open_flags_ok_for_vfs(ir0_flags))
  {
    return -EINVAL;
  }


  path_rc = ir0_resolve_kpath_at(NULL, path_copy, resolved_path,
                                 VFS_PATH_MAX);
  if (path_rc != 0)
    return path_rc;

  return sys_open_vfs_resolved(resolved_path, ir0_flags, mode);
}

/*
 * Linux creat(2): open(@pathname, O_CREAT | O_WRONLY | O_TRUNC, @mode). The
 * access modes are Linux's numbers in IR0 too.
 */
int64_t sys_creat(const char *pathname, mode_t mode)
{
  return sys_open(pathname, (int)(LINUX_O_CREAT | LINUX_O_TRUNC | IR0_O_WRONLY), mode);
}

/*
 * sys_openat - Linux openat(2) subset (AT_FDCWD + directory fd).
 */
int64_t sys_openat(int dirfd, const char *pathname, int flags, mode_t mode)
{
  /* Linux force_o_largefile(): every open is large on 64-bit. */
  flags |= (int)LINUX_O_LARGEFILE;
  char *resolved __free(kfree) = kmalloc(VFS_PATH_MAX);
  if (!resolved)
    return -ENOMEM;
  char *path_copy __free(kfree) = kmalloc(VFS_PATH_MAX);
  if (!path_copy)
    return -ENOMEM;
  int ir0_flags;
  int rc;

  if (!process_get_current())
    return -ESRCH;
  if (!pathname)
    return -EFAULT;

  rc = ir0_resolve_path_at(dirfd, pathname, resolved, VFS_PATH_MAX);
  if (rc != 0)
    return rc;

  strncpy(path_copy, resolved, VFS_PATH_MAX - 1);
  path_copy[VFS_PATH_MAX - 1] = '\0';

  ir0_flags = linux_open_flags_to_ir0(flags);
  ir0_open_flags_log_translation(flags, ir0_flags);
  if (!ir0_open_flags_ok_for_vfs(ir0_flags))
  {
    return -EINVAL;
  }

  return sys_open_vfs_resolved(resolved, ir0_flags, mode);
}

/*
 * fchownat(2)/fchmodat(2) with AT_EMPTY_PATH: operate on the inode referred
 * to by dirfd (OpenRC checkpath uses O_PATH + fchownat(fd, "", …, AT_EMPTY_PATH)).
 */
int fs_resolve_at_empty(int dirfd, char *resolved, size_t resolved_sz)
{
  struct file *f __free(fput) = NULL;
  const char *path;

  if (dirfd == IR0_AT_FDCWD)
    return ir0_resolve_user_path(".", resolved, resolved_sz);

  f = fget(dirfd);
  path = f ? file_path(f) : "";
  if (path[0] == '\0')
    return -EBADF;
  if (strlen(path) >= resolved_sz)
    return -ENAMETOOLONG;
  strcpy(resolved, path);
  return 0;
}

/*
 * Linux fs/namei.c may_mknod(): a directory is EPERM, an unknown type is
 * EINVAL. Mode 0 and S_IFREG both name a regular file.
 */
static int64_t mknod_type(unsigned int mode)
{
  switch (mode & S_IFMT)
  {
  case 0:
  case S_IFREG:
  case S_IFCHR:
  case S_IFBLK:
  case S_IFIFO:
  case S_IFSOCK:
    return 0;
  case S_IFDIR:
    return -EPERM;
  default:
    return -EINVAL;
  }
}

/*
 * mknodat(2) on a resolved path (Linux do_mknodat()): the umask applies,
 * and a device node needs CAP_MKNOD. The node keeps
 * only its (major,minor): open() finds the driver, ENXIO when none.
 * A regular file ignores @dev (Linux vfs_create()).
 */
static int64_t mknod_resolved(const char *resolved, unsigned int mode,
                              unsigned int dev)
{
  const struct ir0_task_cred *cred = ir0_current_cred();
  mode_t type = (mode_t)(mode & S_IFMT);
  mode_t perm = (mode_t)(mode & 07777) & ~(cred ? cred->umask : 0);

  if (type == 0)
    type = S_IFREG;
  /* A 0:0 character device is a whiteout, which anybody may make. */
  if (((type == S_IFCHR && dev != 0) || type == S_IFBLK) &&
      !capable(CAP_MKNOD))
    return -EPERM;
  if (type == S_IFIFO || type == S_IFSOCK || type == S_IFREG)
    dev = 0;
  return vfs_mknod(resolved, type | perm, (dev_t)dev);
}

int64_t sys_mknod(const char *pathname, unsigned int mode, unsigned int dev)
{
  char *resolved __free(kfree) = kmalloc(VFS_PATH_MAX);
  if (!resolved)
    return -ENOMEM;
  int rc;

  if (!process_get_current() || !pathname)
    return -EFAULT;

  rc = (int)mknod_type(mode);
  if (rc != 0)
    return rc;

  if ((mode & S_IFMT) == S_IFIFO && dev != 0)
    return -EINVAL;

  rc = ir0_resolve_user_path(pathname, resolved, VFS_PATH_MAX);
  if (rc != 0)
    return rc;

  return mknod_resolved(resolved, mode, dev);
}

int64_t sys_mknodat(int dirfd, const char *pathname, unsigned int mode,
		    unsigned int dev)
{
  char *resolved __free(kfree) = kmalloc(VFS_PATH_MAX);
  if (!resolved)
    return -ENOMEM;
  int rc;

  if (!process_get_current() || !pathname)
    return -EFAULT;

  rc = (int)mknod_type(mode);
  if (rc != 0)
    return rc;

  if ((mode & S_IFMT) == S_IFIFO && dev != 0)
    return -EINVAL;

  rc = ir0_resolve_path_at(dirfd, pathname, resolved, VFS_PATH_MAX);
  if (rc != 0)
    return rc;

  return mknod_resolved(resolved, mode, dev);
}
