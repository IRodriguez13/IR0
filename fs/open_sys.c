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
#include <ir0/err.h>
#include <ir0/dcache.h>
#include <ir0/file.h>
#include <ir0/fs_struct.h>
#include <ir0/kmem.h>
#include <ir0/paging.h>
#include <ir0/path_user.h>
#include <ir0/shmem.h>
#include "pipe_file.h"
#include "vfs_internal.h"
#include <uapi/linux/openat2.h>

/* What an O_PATH open takes, and what any does (Linux VALID_OPEN_FLAGS). */
#define OPEN_PATH_FLAGS (LINUX_O_PATH | LINUX_O_DIRECTORY | LINUX_O_NOFOLLOW | \
                         LINUX_O_CLOEXEC)
#define OPEN_FLAGS (OPEN_PATH_FLAGS | IR0_O_ACCMODE | LINUX_O_CREAT | \
                    LINUX_O_EXCL | LINUX_O_NOCTTY | LINUX_O_TRUNC | \
                    LINUX_O_APPEND | LINUX_O_NONBLOCK | LINUX_O_ASYNC | \
                    LINUX_O_DSYNC | LINUX_O_SYNC | LINUX_O_DIRECT | \
                    LINUX_O_LARGEFILE | LINUX_O_NOATIME | LINUX___O_TMPFILE)
#define OPEN_HOW_SIZE_VER0 24U
#define DELETED_SUFFIX " (deleted)"

int file_name_now(const struct file *f, char *buf, size_t size)
{
  const char *name = file_path(f);
  struct path path;
  int dead;
  int len;

  if (file_get_path(f, &path) == 0)
  {
    /* Linux d_path(): the name that it had, and that it has it no more. */
    dead = d_is_dead(path.dentry);
    len = d_absolute_path(&path, buf, size);
    path_put(&path);
    if (len >= 0 && dead)
    {
      if ((size_t)len + sizeof(DELETED_SUFFIX) > size)
        return -ENAMETOOLONG;
      memcpy(buf + len, DELETED_SUFFIX, sizeof(DELETED_SUFFIX));
    }
    return len < 0 ? len : 0;
  }
  if (strlen(name) >= size)
    return -ENAMETOOLONG;
  strcpy(buf, name);
  return 0;
}

/*
 * open(2) of the FIFO at @file, called @name: an end of its pipe (Linux fifo_open()).
 * The descriptor appears only once the open is complete, so a task that
 * dies waiting for its partner has no half-made descriptor.
 */
static int64_t open_fifo_fd(const char *name, const struct path *file,
                            int ir0_flags)
{
  struct file *f;
  pipe_t *pipe;
  unsigned int seen;
  int met;
  int accmode = ir0_flags & O_ACCMODE;
  int end = accmode == O_WRONLY ? 1 : 0;
  int fd;

  if (accmode != O_WRONLY && accmode != O_RDONLY && accmode != O_RDWR)
    return -EINVAL;
  pipe = pipe_fifo_get(file->dentry->d_inode);
  if (!pipe)
    return -ENOMEM;
  /*
   * A partner opens before the count, between both, or changes the count: one
   * that waits for this open may be done with the pipe before it goes on.
   */
  seen = pipe_partner_count(pipe, end);
  met = pipe_named_peer_is_open(pipe, end);
  f = pipe_file_alloc(pipe, ir0_flags, name);
  pipe_wait_leave(pipe);
  if (IS_ERR(f))
    return PTR_ERR(f);
  file_set_path(f, file);
  if (met)
    fd = 0;
  else if (!(ir0_flags & IR0_O_NONBLOCK))
    fd = pipe_wait_for_partner(pipe, end, seen);
  else
    /* fifo(7): only a writer needs its partner then. */
    fd = end == 1 && pipe_partner_count(pipe, end) == seen ? -ENXIO : 0;
  if (fd == 0)
    fd = fd_install_file(f, ir0_flags);
  if (fd < 0)
    fput(f);
  return fd;
}

/* open(2) of the device node at @file, called @name. */
static int64_t open_device_fd(const char *name, const struct path *file,
                              int ir0_flags)
{
  devfs_node_t *node;
  struct file *f;
  stat_t st;
  int ret;

  ret = inode_stat(file->dentry->d_inode, &st);
  if (ret != 0)
    return ret;
  node = devfs_find_node_by_rdev((uint32_t)st.st_rdev, st.st_mode);
  if (!node)
    return -ENXIO;
  ret = devfs_file_open(name, node, ir0_flags, &f);
  if (ret < 0)
    return ret;
  file_set_path(f, file);
  ret = fd_install_file(f, ir0_flags);
  if (ret < 0)
    fput(f);
  return ret;
}

/*
 * One more open of @target, which is nowhere in the tree, by its link in
 * /proc/<pid>/fd or ns: a new end of a pipe, the memory of a memfd in the mode
 * asked for, the same namespace. A socket or another anonymous file has no
 * open(2).
 */
static int64_t reopen_fd(struct file *target, int ir0_flags)
{
  struct file *f;
  int fd = 0;

  switch (file_type(target))
  {
  case FILE_PIPE:
    f = pipe_file_alloc(target->private_data, ir0_flags, file_path(target));
    break;
  case FILE_SHMEM:
    f = shmem_file_reopen(target, ir0_flags);
    if (!IS_ERR(f) && (ir0_flags & IR0_O_TRUNC) &&
        (ir0_flags & IR0_O_ACCMODE) != IR0_O_RDONLY)
      fd = shmem_truncate(f, 0);
    break;
  case FILE_NSFS:
    return ns_open_inode(target->private_data, ir0_flags);
  default:
    return -ENXIO;
  }
  if (IS_ERR(f))
    return PTR_ERR(f);
  if (fd == 0)
    fd = fd_install_file(f, ir0_flags);
  if (fd < 0)
    fput(f);
  return fd;
}

/* open(2) of @special, which the caller may open. */
static int64_t open_special(const struct vfs_special *special, int ir0_flags)
{
  const struct path *file = &special->path;
  char *name __free(putname) = NULL;
  struct inode *inode;

  if (special->file)
    return reopen_fd(special->file, ir0_flags);
  inode = file->dentry->d_inode;
  if (inode->i_sb->io_op->open_fd)
    return inode->i_sb->io_op->open_fd(inode, ir0_flags);
  name = __getname();
  if (!name)
    return -ENOMEM;
  /* To be shown only. */
  if (d_absolute_path(file, name, VFS_PATH_MAX) < 0)
    name[0] = '\0';
  return S_ISFIFO(inode->i_mode) ? open_fifo_fd(name, file, ir0_flags)
                                 : open_device_fd(name, file, ir0_flags);
}

/* A descriptor and a file for open(2), before it looks for the name. */
static int open_vfs_prepare(int ir0_flags, struct file **f)
{
  int fd = get_unused_fd_flags(0, ir0_flags);

  if (fd < 0)
    return fd;
  *f = alloc_empty_file(ir0_flags);
  if (IS_ERR(*f))
  {
    put_unused_fd(fd);
    return (int)PTR_ERR(*f);
  }
  return fd;
}

/*
 * What open_vfs_prepare() gave names the open file @vf: the result @ret of
 * the open(2) that made it, or that one's error.
 */
static int64_t open_vfs_install(int fd, struct file *f, int ret,
                                struct vfs_file *vf)
{
  if (ret != 0)
  {
    file_free(f);
    put_unused_fd(fd);
    return ret;
  }
  f->private_data = vf;
  fd_install(fd, f);
  return fd;
}

/*
 * open(2) O_TMPFILE (Linux build_open_flags(), do_tmpfile()): O_TMPFILE
 * carries O_DIRECTORY and takes no O_CREAT; the file must be writable.
 * The descriptor is a regular file: it keeps neither flag.
 */
static int64_t open_tmpfile_fd(const struct path *dir, const char *name,
                               unsigned int lookup, int ir0_flags, mode_t mode)
{
  struct vfs_file *vfs_file = NULL;
  struct file *f;
  int accmode = ir0_flags & O_ACCMODE;
  int ret;
  int fd;

  if (!(ir0_flags & IR0_O_DIRECTORY) || (ir0_flags & IR0_O_CREAT) ||
      (accmode != O_WRONLY && accmode != O_RDWR))
    return -EINVAL;
  ir0_flags &= ~(IR0_O_TMPFILE | IR0_O_DIRECTORY);
  fd = open_vfs_prepare(ir0_flags, &f);
  if (fd < 0)
    return fd;
  ret = vfs_tmpfile(dir, name, lookup, ir0_flags, mode, &vfs_file);
  return open_vfs_install(fd, f, ret, vfs_file);
}

/* open(2) of @name from @dir on, with the LOOKUP_* of openat2(2) in @lookup. */
static int64_t open_name(const struct path *dir, const char *name,
                         unsigned int lookup, int ir0_flags, mode_t mode)
{
  struct vfs_special special = { .lookup = lookup };
  struct vfs_file *vfs_file = NULL;
  struct file *f;
  int64_t ret;
  int fd;

  if ((ir0_flags & IR0_O_CREAT) && (ir0_flags & IR0_O_DIRECTORY))
    return -EINVAL;
  if (ir0_flags & IR0_O_TMPFILE)
    return open_tmpfile_fd(dir, name, lookup, ir0_flags, mode);
  fd = open_vfs_prepare(ir0_flags, &f);
  if (fd < 0)
    return fd;
  ret = vfs_open(dir, name, ir0_flags, mode, &vfs_file, &special);
  ret = open_vfs_install(fd, f, (int)ret, vfs_file);
  if (ret == 1 && !vfs_file)
    ret = open_special(&special, ir0_flags);
  path_put(&special.path);
  if (special.file)
    fput(special.file);
  return ret;
}

int64_t file_open_fd(const char *kpath, int flags)
{
  int ir0_flags = linux_open_flags_to_ir0(flags);

  if (!ir0_open_flags_ok_for_vfs(ir0_flags))
    return -EINVAL;
  return open_name(NULL, kpath, 0, ir0_flags, 0);
}

/* Open file and return file descriptor */
int64_t sys_open(const char *pathname, int flags, mode_t mode)
{
  return sys_openat(IR0_AT_FDCWD, pathname, flags, mode);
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
  struct user_name un;
  int64_t ret;
  int ir0_flags;

  ret = user_name_get(dirfd, pathname, 0, &un);
  ir0_flags = linux_open_flags_to_ir0(flags);
  ir0_open_flags_log_translation(flags, ir0_flags);
  if (ret == 0)
    ret = ir0_open_flags_ok_for_vfs(ir0_flags)
              ? open_name(un.dir, un.name, 0, ir0_flags, mode) : -EINVAL;
  user_name_put(&un);
  return ret;
}

/* The LOOKUP_* flags of the RESOLVE_* in @resolve. */
static unsigned int resolve_to_lookup(uint64_t resolve)
{
  static const struct
  {
    unsigned int resolve;
    unsigned int lookup;
  } map[] = {
      {RESOLVE_NO_XDEV, LOOKUP_NO_XDEV},
      {RESOLVE_NO_MAGICLINKS, LOOKUP_NO_MAGICLINKS},
      {RESOLVE_NO_SYMLINKS, LOOKUP_NO_SYMLINKS},
      {RESOLVE_BENEATH, LOOKUP_BENEATH},
      {RESOLVE_IN_ROOT, LOOKUP_IN_ROOT},
      {RESOLVE_CACHED, LOOKUP_CACHED},
  };
  unsigned int lookup = 0;
  size_t i;

  for (i = 0; i < sizeof(map) / sizeof(map[0]); i++)
    if (resolve & map[i].resolve)
      lookup |= map[i].lookup;
  return lookup;
}

/* What open(2) lets pass, openat2(2) refuses (Linux build_open_flags()). */
static int open_how_check(const struct open_how *how)
{
  const uint64_t resolve = RESOLVE_NO_XDEV | RESOLVE_NO_MAGICLINKS |
                           RESOLVE_NO_SYMLINKS | RESOLVE_BENEATH |
                           RESOLVE_IN_ROOT | RESOLVE_CACHED;
  const uint64_t scope = RESOLVE_BENEATH | RESOLVE_IN_ROOT;
  const uint64_t makes = LINUX_O_CREAT | LINUX___O_TMPFILE;

  if ((how->flags & ~(uint64_t)OPEN_FLAGS) || (how->resolve & ~resolve) ||
      (how->resolve & scope) == scope)
    return -EINVAL;
  if (how->mode & ~(uint64_t)((how->flags & makes) ? 07777 : 0))
    return -EINVAL;
  if ((how->flags & LINUX_O_PATH) && (how->flags & ~(uint64_t)OPEN_PATH_FLAGS))
    return -EINVAL;
  /* These go to the disk. */
  if ((how->resolve & RESOLVE_CACHED) && (how->flags & (makes | LINUX_O_TRUNC)))
    return -EAGAIN;
  return 0;
}

int64_t sys_openat2(int dirfd, const char *pathname, const struct open_how *uhow,
                    size_t size)
{
  struct open_how how;
  struct user_name un;
  int64_t ret;
  int flags;

  if (size < OPEN_HOW_SIZE_VER0)
    return -EINVAL;
  if (size > PAGE_SIZE_4KB)
    return -E2BIG;
  ret = copy_struct_from_user(&how, sizeof(how), uhow, size);
  if (ret == 0)
    ret = open_how_check(&how);
  if (ret != 0)
    return ret;
  flags = (int)how.flags;
  if (!(flags & (int)LINUX_O_PATH))
    flags |= (int)LINUX_O_LARGEFILE;
  ret = user_name_get(dirfd, pathname,
                      (how.resolve & RESOLVE_IN_ROOT) ? USER_NAME_IN_ROOT : 0, &un);
  if (ret == 0)
    ret = open_name(un.dir, un.name, resolve_to_lookup(how.resolve),
                    linux_open_flags_to_ir0(flags), (mode_t)how.mode);
  user_name_put(&un);
  return ret;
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
 * mknodat(2) of @un (Linux do_mknodat()): the umask applies,
 * and a device node needs CAP_MKNOD. The node keeps
 * only its (major,minor): open() finds the driver, ENXIO when none.
 * A regular file ignores @dev (Linux vfs_create()).
 */
static int64_t mknod_name(const struct user_name *un, unsigned int mode,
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
  return vfs_mknod(un->dir, un->name, type | perm, (dev_t)dev);
}

int64_t sys_mknod(const char *pathname, unsigned int mode, unsigned int dev)
{
  return sys_mknodat(IR0_AT_FDCWD, pathname, mode, dev);
}

int64_t sys_mknodat(int dirfd, const char *pathname, unsigned int mode,
		    unsigned int dev)
{
  struct user_name un;
  int64_t rc;

  if (!process_get_current() || !pathname)
    return -EFAULT;
  rc = mknod_type(mode);
  if (rc != 0)
    return rc;
  if ((mode & S_IFMT) == S_IFIFO && dev != 0)
    return -EINVAL;
  rc = user_name_get(dirfd, pathname, 0, &un);
  if (rc == 0)
    rc = mknod_name(&un, mode, dev);
  user_name_put(&un);
  return rc;
}
