/* SPDX-License-Identifier: GPL-3.0-only */
/**
 * IR0 Kernel — Core system software
 * Copyright (C) 2026  Iván Rodriguez
 *
 * File: open_sys.c
 * Description: open/openat/mknod and path-resolution syscalls.
 */

#include "fs_syscalls_internal.h"
#include <ir0/cpu.h>
#include <ir0/kmem.h>


static int fs_dirfd_base_path(int dirfd, char *base, size_t base_sz)
{
  fd_entry_t *fdt;
  stat_t st;
  const char *cwd;

  if (!process_get_current())
    return -ESRCH;

  if (dirfd == IR0_AT_FDCWD)
  {
    cwd = process_get_current()->cwd;
    if (!cwd || cwd[0] != '/')
      cwd = "/";
    strncpy(base, cwd, base_sz - 1);
    base[base_sz - 1] = '\0';
    return 0;
  }

  fdt = get_process_fd_table();
  if (!fdt || dirfd < 0 || dirfd >= ir0_fd_span() || !fdt[dirfd].in_use)
    return -EBADF;
  if (fdt[dirfd].path[0] != '/')
    return -EBADF;
  if (vfs_stat(fdt[dirfd].path, &st) != 0)
    return -ENOTDIR;
  if (!S_ISDIR(st.st_mode))
    return -ENOTDIR;

  strncpy(base, fdt[dirfd].path, base_sz - 1);
  base[base_sz - 1] = '\0';
  return 0;
}

int ir0_resolve_path_at(int dirfd, const char *user_path, char *resolved,
                        size_t resolved_sz)
{
  char *path_copy __free(kfree) = kmalloc(VFS_PATH_MAX);
  if (!path_copy)
    return -ENOMEM;
  char *dirpath __free(kfree) = kmalloc(VFS_PATH_MAX);
  if (!dirpath)
    return -ENOMEM;
  long len;
  int rc;

  if (!process_get_current())
    return -ESRCH;
  if (!user_path || !resolved || resolved_sz == 0)
    return -EFAULT;
  len = copy_path_from_user(path_copy, user_path, IR0_PATH_MAX);
  if (len < 0)
    return (int)len;
  if (path_copy[0] == '\0')
    return -ENOENT;

  if (path_copy[0] == '/')
  {
    rc = ir0_resolve_kpath_at(IR0_AT_FDCWD, path_copy, resolved, resolved_sz,
                              process_get_current()->cwd, process_get_current()->root);
    return rc ? rc : ir0_path_walk_search(resolved);
  }

  if (dirfd != IR0_AT_FDCWD)
  {
    rc = fs_dirfd_base_path(dirfd, dirpath, VFS_PATH_MAX);
    if (rc != 0)
      return rc;
    /*
     * dirfd path is already host-absolute (may be outside the jail).
     * Do not re-apply process root (Linux openat via outside fd).
     */
    rc = ir0_resolve_kpath_at(IR0_AT_FDCWD, path_copy, resolved, resolved_sz,
                              dirpath, NULL);
    return rc ? rc : ir0_path_walk_search(resolved);
  }

  return ir0_resolve_user_path_at(dirfd, user_path, resolved, resolved_sz,
                                  process_get_current()->cwd, process_get_current()->root);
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
static int open_fifo_fd(const char *path, struct inode *inode, int ir0_flags)
{
  fd_entry_t entry;
  fd_entry_t *fd_table;
  pipe_t *pipe;
  unsigned int seen;
  int accmode;
  int fd;
  int rc;

  accmode = ir0_flags & O_ACCMODE;
  if (accmode != O_WRONLY && accmode != O_RDONLY && accmode != O_RDWR)
    return -EINVAL;
  pipe = pipe_fifo_get(inode);
  if (!pipe)
    return -ENOMEM;

  memset(&entry, 0, sizeof(entry));
  entry.in_use = true;
  strncpy(entry.path, path, sizeof(entry.path) - 1);
  entry.flags = ir0_flags;
  entry.fd_flags = (ir0_flags & O_CLOEXEC) ? FD_CLOEXEC : 0;
  entry.vfs_file = (void *)pipe;
  entry.is_pipe = true;
  entry.pipe_end = accmode == O_WRONLY ? 1 : 0;

  seen = pipe_partner_count(pipe, entry.pipe_end);
  pipe_fd_entry_acquire_refs(&entry);
  pipe_wait_leave(pipe);
  rc = fifo_open_wait_peer(pipe, entry.pipe_end, ir0_flags, seen);
  if (rc == 0)
  {
    fd = fd_alloc_lowest(0);
    fd_table = get_process_fd_table();
    rc = fd < 0 ? fd : (fd_table ? 0 : -ESRCH);
  }
  if (rc != 0)
  {
    pipe_fd_entry_release_refs(pipe, &entry);
    return rc;
  }
  fd_table[fd] = entry;
  fd_slot_note_created(&fd_table[fd]);
  return fd;
}

static int devfs_bind_fd_slot(const char *path, devfs_node_t *node, int ir0_flags)
{
  fd_entry_t *fd_table;
  int fd;

  if (!node || !path)
    return -EINVAL;

  fd = fd_alloc_lowest(0);
  if (fd < 0)
    return fd;
  fd_table = get_process_fd_table();
  if (!fd_table)
    return -ESRCH;

  memset(&fd_table[fd], 0, sizeof(fd_table[fd]));
  fd_table[fd].in_use = true;
  fd_entry_devfs_bind(&fd_table[fd], node);
  fd_table[fd].is_pipe = false;
  fd_table[fd].pipe_end = -1;
  fd_table[fd].vfs_file = NULL;
  fd_table[fd].offset = 0;
  fd_table[fd].flags = ir0_flags;
  fd_table[fd].fd_flags = 0;
  strncpy(fd_table[fd].path, path, sizeof(fd_table[fd].path) - 1);
  fd_table[fd].path[sizeof(fd_table[fd].path) - 1] = '\0';

  if (devfs_is_ptmx_device(node->entry.device_id))
  {
    int slot = devfs_pty_take_pending_master_slot();

    if (slot < 0)
    {
      fd_table[fd].in_use = false;
      return -EIO;
    }
    fd_table[fd].vfs_file = devfs_pty_vfs_mark(slot);
  }

  /*
   * Finite text devices: capture a per-open snapshot so read() honors
   * offset and reaches EOF, as a regular file does. Failure falls back to
   * ops->read bounce+slice.
   */
  if (devfs_node_wants_text_snap(node->entry.device_id))
    fd_table[fd].vfs_file = devfs_text_snap_capture(node->entry.device_id);

  /* A node with per-open operations keeps its own state per descriptor. */
  if (node->fops && node->fops->open)
  {
    void *priv = NULL;
    int rc = node->fops->open(node, ir0_flags, &priv);

    if (rc < 0)
    {
      fd_table[fd].in_use = false;
      return rc;
    }
    fd_table[fd].vfs_file = priv;
  }

  if (DEBUG_VFS)
  {
    klog_debug_fmt("VFS", "[VFS][OPEN] path=%s fd=%llx dev_id=%x", path, (unsigned long long)((uint64_t)fd), (unsigned)(node->entry.device_id));
  }

  /*
   * devfs is a resource provider just like VFS, pipes and sockets.  Register
   * its lifecycle before the descriptor becomes observable by fork/dup/exit.
   */
  fd_slot_note_created(&fd_table[fd]);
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

/* A new descriptor on the open device @node (devfs_open_node() and a slot). */
static int64_t open_devfs_node_fd(const char *path, devfs_node_t *node,
                                  int ir0_flags)
{
  int64_t ret;

  ensure_devfs_init();
  ret = devfs_open_node(node, ir0_flags);
  if (ret < 0)
    return ret;
  ret = devfs_bind_fd_slot(path, node, ir0_flags);
  if (ret < 0)
  {
    devfs_pty_abort_pending_master();
    devfs_close_node(node);
  }
  return ret;
}

/*
 * open(2) of /proc/<pid>/fd/<n> (Linux proc_fd_link(), a magic link): the
 * open file itself, not the name its link shows. A pipe or FIFO gets a new
 * end of the same pipe (fifo_open() on the pipe inode), a device a new open
 * of the same driver, the console stdio slots the console; a socket or
 * another anonymous file is ENXIO. A file with a name returns 1: the
 * caller follows the name, which reaches the same inode. Who may use
 * another task's links is proc_access_path()'s (owner or root), as for
 * readlink.
 */
static int64_t open_proc_fd_link(const char *path, int ir0_flags)
{
  const struct ir0_task_cred *cred = ir0_current_cred();
  fd_entry_t entry;
  fd_entry_t opened;
  devfs_node_t *node = NULL;
  process_t *proc;
  unsigned long irqf;
  pid_t pid;
  int n;
  int fd;
  int64_t ret;

  if (proc_fd_link_parse(path, &pid, &n) != 0)
    return 1;
  if (cred && proc_access_path(path, cred->euid) != 0)
    return -EACCES;
  memset(&opened, 0, sizeof(opened));
  irqf = irq_save();
  proc = pid > 0 ? process_find_by_pid(pid) : process_get_current();
  if (!proc || !files_struct_live(proc->files) || n >= proc->files->max_fds ||
      !proc->files->fd_table[n].in_use)
  {
    irq_restore(irqf);
    return -ENOENT;
  }
  entry = proc->files->fd_table[n];
  if (entry.is_pipe && entry.vfs_file)
  {
    int accmode = ir0_flags & O_ACCMODE;

    opened.in_use = true;
    strncpy(opened.path, entry.path, sizeof(opened.path) - 1);
    opened.flags = ir0_flags;
    opened.fd_flags = (ir0_flags & O_CLOEXEC) ? FD_CLOEXEC : 0;
    opened.vfs_file = entry.vfs_file;
    opened.is_pipe = true;
    opened.pipe_end = accmode == O_WRONLY ? 1 : 0;
    /* The pipe lives while the target's end does: take ours first. */
    pipe_fd_entry_acquire_refs(&opened);
  }
  irq_restore(irqf);

  if (opened.is_pipe)
  {
    fd = fd_alloc_lowest(0);
    if (fd >= 0 && !get_process_fd_table())
      fd = -ESRCH;
    if (fd < 0)
    {
      pipe_fd_entry_release_refs((pipe_t *)opened.vfs_file, &opened);
      return fd;
    }
    get_process_fd_table()[fd] = opened;
    fd_slot_note_created(&get_process_fd_table()[fd]);
    return fd;
  }
  if (entry.is_socket || entry.is_epoll || entry.is_eventfd ||
      entry.is_timerfd || entry.is_memfd)
    return -ENXIO;
  if (entry.is_devfs)
    node = fd_entry_devfs_node(&entry);
  else if (!entry.vfs_file && n <= 2)
    node = devfs_find_node_by_rdev(IR0_MKDEV(5, 1));
  if (!node)
    return 1;
  {
    stat_t st;
    char *dpath __free(kfree) = kmalloc(VFS_PATH_MAX);
    if (!dpath)
      return -ENOMEM;

    /* The permissions of the device node, as open(2) of /dev checks. */
    snprintf(dpath, VFS_PATH_MAX, "/dev/%s", node->entry.name);
    if (vfs_stat(dpath, &st) == 0 &&
        generic_permission(cred, &st, open_access_mask(ir0_flags)) != 0)
      return -EACCES;
    ret = open_devfs_node_fd(dpath, node, ir0_flags);
  }
  return ret;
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
    ret = ir0_resolve_kpath_at(IR0_AT_FDCWD, target, path, size, dir,
                               process_get_current() ? process_get_current()->root : NULL);
    if (ret != 0)
      return ret;
  }
  return -ELOOP;
}

/* Fill the slot @e for the open file @vfs_file of @path. */
static void open_fd_install(fd_entry_t *e, const char *path, int flags,
                            struct vfs_file *vfs_file)
{
  e->in_use = true;
  strncpy(e->path, path, sizeof(e->path) - 1);
  e->path[sizeof(e->path) - 1] = '\0';
  e->flags = flags;
  e->fd_flags = (flags & O_CLOEXEC) ? FD_CLOEXEC : 0;
  e->vfs_file = vfs_file;
  if (flags & O_DIRECTORY)
    e->offset = 0;
  else
    e->offset = vfs_file ? vfs_file->pos : 0;
  e->is_pipe = false;
  e->is_socket = false;
  fd_entry_devfs_unbind(e);
  e->is_epoll = false;
  e->pipe_end = -1;
  fd_slot_note_created(e);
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
  fd_entry_t *fd_table;
  int64_t ret;
  int fd;

  if (!(ir0_flags & IR0_O_DIRECTORY) || (ir0_flags & IR0_O_CREAT) ||
      (accmode != O_WRONLY && accmode != O_RDWR))
    return -EINVAL;
  ir0_flags &= ~(IR0_O_TMPFILE | IR0_O_DIRECTORY);
  fd = fd_alloc_lowest(0);
  if (fd < 0)
    return fd;
  fd_table = get_process_fd_table();
  if (!fd_table)
    return -ESRCH;
  ret = vfs_tmpfile(dir, ir0_flags, mode, &vfs_file);
  if (ret != 0)
    return ret;
  open_fd_install(&fd_table[fd], vfs_file->path, ir0_flags, vfs_file);
  return fd;
}

static int64_t sys_open_vfs_resolved(char *path_to_use, int ir0_flags,
                                     int linux_open_flags, mode_t mode,
                                     int dirfd_dbg)
{
  int flags;
  int64_t open_ret;
  int path_rc;
  fd_entry_t *fd_table;
  int fd;
  struct vfs_file *vfs_file;
  int ret;

  (void)linux_open_flags;
  (void)dirfd_dbg;

  if (!path_to_use || path_to_use[0] != '/')
    return -EINVAL;

  flags = ir0_flags;
  if (flags & IR0_O_TMPFILE)
    return open_tmpfile_fd(path_to_use, flags, mode);

  /* open(2) O_NOFOLLOW: a symlink as the last component is ELOOP. */
  if (ir0_flags & IR0_O_NOFOLLOW)
  {
    stat_t lst;

    if (vfs_stat(path_to_use, &lst) == 0 && S_ISLNK(lst.st_mode))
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
   * and a socket cannot be opened.
   */
  {
    struct inode *node = NULL;
    stat_t sst;

    if (vfs_lookup_inode(path_to_use, &node) == 0 && node &&
        !S_ISREG(node->i_mode) && !S_ISDIR(node->i_mode))
    {
      int64_t drc = inode_stat(node, &sst);

      /*
       * Linux do_open(): O_DIRECTORY on a non-directory is ENOTDIR from
       * the lookup, before a FIFO open waits for its other end.
       */
      if (drc == 0 && (ir0_flags & IR0_O_DIRECTORY))
        drc = -ENOTDIR;
      if (drc == 0 && S_ISSOCK(sst.st_mode))
        drc = -ENXIO;
      if (drc == 0)
        drc = generic_permission(ir0_current_cred(), &sst,
                                 open_access_mask(ir0_flags));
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
        devfs_node_t *dn = devfs_find_node_by_rdev((uint32_t)sst.st_rdev);

        if (!dn)
          return -ENXIO;
        ensure_devfs_init();
        drc = devfs_open_node(dn, ir0_flags);
        if (drc < 0)
          return drc;
        open_ret = devfs_bind_fd_slot(path_to_use, dn, ir0_flags);
        if (open_ret < 0)
        {
          devfs_pty_abort_pending_master();
          devfs_close_node(dn);
        }
        return open_ret;
      }
    }
    else
    {
      iput(node);
    }
  }

  if (flags & O_DIRECTORY)
  {
    stat_t st;

    path_rc = vfs_stat(path_to_use, &st);
    if (path_rc != 0)
      return path_rc;
    /* The lookup fails on a non-directory before any permission check. */
    if (!S_ISDIR(st.st_mode))
      return -ENOTDIR;
    /*
     * opendir(3) reads the directory: it needs read, while search is the
     * path walk's business. Opening one for write is EISDIR (vfs_open()).
     */
    if ((flags & O_ACCMODE) == O_RDONLY &&
        generic_permission(ir0_current_cred(), &st, ACCESS_READ) != 0)
      return -EACCES;
  }
  else if (flags & O_CREAT)
  {
    stat_t st;

    if (vfs_stat(path_to_use, &st) != 0)
    {
      char *parent __free(kfree) = kmalloc(VFS_PATH_MAX);
      if (!parent)
        return -ENOMEM;
      stat_t pst;

      if (get_parent_path(path_to_use, parent, VFS_PATH_MAX) != 0)
        return -ENAMETOOLONG;
      /*
       * Missing parent is ENOENT (Linux path_openat()), not EACCES.
       */
      if (vfs_stat(parent, &pst) != 0)
      {
        return -ENOENT;
      }
      if (vfs_stat(parent, &pst) != 0 ||
          generic_permission(ir0_current_cred(), &pst,
                             ACCESS_EXEC | ACCESS_WRITE) != 0)
      {
        return -EACCES;
      }
    }
    else
    {
      int access_mode = 0;
      int accmode = flags & O_ACCMODE;

      if (accmode == O_RDONLY || accmode == O_RDWR)
        access_mode |= ACCESS_READ;
      if (accmode == O_WRONLY || accmode == O_RDWR)
        access_mode |= ACCESS_WRITE;
      if (access_mode &&
          (vfs_stat(path_to_use, &st) != 0 ||
           generic_permission(ir0_current_cred(), &st, access_mode) != 0))
      {
        return -EACCES;
      }
    }
  }
  else
  {
    int access_mode = 0;
    int accmode = flags & O_ACCMODE;
    stat_t st;

    if (accmode == O_RDONLY || accmode == O_RDWR)
      access_mode |= ACCESS_READ;
    if (accmode == O_WRONLY || accmode == O_RDWR)
      access_mode |= ACCESS_WRITE;
    /*
     * Linux: missing path → ENOENT from lookup, not EACCES from a prior
     * permission probe on a non-existent inode.
     */
    if (access_mode && vfs_stat(path_to_use, &st) == 0 &&
        (vfs_stat(path_to_use, &st) != 0 ||
         generic_permission(ir0_current_cred(), &st, access_mode) != 0))
    {
      return -EACCES;
    }
  }

  fd = fd_alloc_lowest(0);
  if (fd < 0)
    return fd;
  fd_table = get_process_fd_table();
  if (!fd_table)
    return -ESRCH;

  vfs_file = NULL;
  ret = vfs_open(path_to_use, flags, mode, &vfs_file);
  if (ret != 0)
  {
    return ret;
  }

  if (flags & O_DIRECTORY)
  {
    stat_t st;

    if (vfs_stat(path_to_use, &st) < 0)
    {
      if (vfs_file)
        vfs_close(vfs_file);
      return -ENOTDIR;
    }
    if (!S_ISDIR(st.st_mode))
    {
      if (vfs_file)
        vfs_close(vfs_file);
      return -ENOTDIR;
    }
  }

  open_fd_install(&fd_table[fd], path_to_use, flags, vfs_file);
  return fd;
}

/* Open file and return file descriptor */
int64_t sys_open(const char *pathname, int flags, mode_t mode)
{
  char *path_copy __free(kfree) = kmalloc(VFS_PATH_MAX);
  if (!path_copy)
    return -ENOMEM;
  char *resolved_path __free(kfree) = kmalloc(VFS_PATH_MAX);
  if (!resolved_path)
    return -ENOMEM;
  int ir0_flags;
  int linux_open_flags = flags;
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


  path_rc = ir0_resolve_kpath_at(IR0_AT_FDCWD, path_copy, resolved_path,
                                 VFS_PATH_MAX, process_get_current()->cwd,
                                 process_get_current()->root);
  if (path_rc != 0)
    return path_rc;

  return sys_open_vfs_resolved(resolved_path, ir0_flags, linux_open_flags,
                                  mode, IR0_AT_FDCWD);
}

/*
 * sys_openat - Linux openat(2) subset (AT_FDCWD + directory fd).
 */
int64_t sys_openat(int dirfd, const char *pathname, int flags, mode_t mode)
{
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

  return sys_open_vfs_resolved(resolved, ir0_flags, flags, mode, dirfd);
}

/*
 * fchownat(2)/fchmodat(2) with AT_EMPTY_PATH: operate on the inode referred
 * to by dirfd (OpenRC checkpath uses O_PATH + fchownat(fd, "", …, AT_EMPTY_PATH)).
 */
int fs_resolve_at_empty(int dirfd, char *resolved, size_t resolved_sz)
{
  fd_entry_t *fd_table;

  if (!process_get_current())
    return -ESRCH;

  if (dirfd == IR0_AT_FDCWD)
  {
    return ir0_resolve_user_path(".", resolved, resolved_sz,
                               process_get_current()->cwd, process_get_current()->root);
  }

  if (dirfd < 0 || dirfd >= ir0_fd_span())
    return -EBADF;

  fd_table = get_process_fd_table();
  if (!fd_table || !fd_table[dirfd].in_use || fd_table[dirfd].path[0] == '\0')
    return -EBADF;

  if (strlen(fd_table[dirfd].path) >= resolved_sz)
    return -ENAMETOOLONG;

  memcpy(resolved, fd_table[dirfd].path, strlen(fd_table[dirfd].path) + 1);
  return 0;
}

/*
 * mknodat(2) on a resolved path (Linux do_mknodat()): the umask applies,
 * and a device node needs CAP_MKNOD, which is root in IR0. The node keeps
 * only its (major,minor): open() finds the driver, ENXIO when none.
 */
static int64_t mknod_resolved(const char *resolved, unsigned int mode,
                              unsigned int dev)
{
  const struct ir0_task_cred *cred = ir0_current_cred();
  mode_t perm = (mode_t)(mode & 07777) & ~(cred ? cred->umask : 0);

  if (((mode & S_IFMT) == S_IFCHR || (mode & S_IFMT) == S_IFBLK) &&
      !ir0_cred_is_root())
    return -EPERM;
  if ((mode & S_IFMT) == S_IFIFO || (mode & S_IFMT) == S_IFSOCK)
    dev = 0;
  return vfs_mknod(resolved, (mode_t)(mode & S_IFMT) | perm, (dev_t)dev);
}

int64_t sys_mknod(const char *pathname, unsigned int mode, unsigned int dev)
{
  char *resolved __free(kfree) = kmalloc(VFS_PATH_MAX);
  if (!resolved)
    return -ENOMEM;
  int rc;

  if (!process_get_current() || !pathname)
    return -EFAULT;

  if ((mode & S_IFMT) != S_IFIFO &&
      (mode & S_IFMT) != S_IFSOCK &&
      (mode & S_IFMT) != S_IFCHR &&
      (mode & S_IFMT) != S_IFBLK)
    return -ENOSYS;

  if ((mode & S_IFMT) == S_IFIFO && dev != 0)
    return -EINVAL;

  rc = ir0_resolve_user_path(pathname, resolved, VFS_PATH_MAX,
                             process_get_current()->cwd, process_get_current()->root);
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

  if ((mode & S_IFMT) != S_IFIFO &&
      (mode & S_IFMT) != S_IFSOCK &&
      (mode & S_IFMT) != S_IFCHR &&
      (mode & S_IFMT) != S_IFBLK)
    return -ENOSYS;

  if ((mode & S_IFMT) == S_IFIFO && dev != 0)
    return -EINVAL;

  rc = ir0_resolve_path_at(dirfd, pathname, resolved, VFS_PATH_MAX);
  if (rc != 0)
    return rc;

  return mknod_resolved(resolved, mode, dev);
}
