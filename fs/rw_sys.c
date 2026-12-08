/* SPDX-License-Identifier: GPL-3.0-only */
/**
 * IR0 Kernel — Core system software
 * Copyright (C) 2026  Iván Rodriguez
 *
 * File: rw_sys.c
 * Description: read/write/readv/writev syscalls.
 */

#include "fs_syscalls_internal.h"
#include <net/socket_syscalls.h>

static devfs_node_t *devfs_node_from_fd(int fd)
{
  fd_entry_t *fd_table = get_process_fd_table();

  if (!fd_table || fd < 0 || fd >= ir0_fd_span() || !fd_table[fd].in_use)
    return NULL;
  if (!fd_table[fd].is_devfs)
    return NULL;
  ensure_devfs_init();
  return fd_entry_devfs_node(&fd_table[fd]);
}

/*
 * devfs_resolve_read_fd - Bound fd_table slot with is_devfs (no virtual FD_DEV).
 * @offset_out: file offset from fd_table when bound.
 */
static devfs_node_t *devfs_resolve_read_fd(int fd, off_t *offset_out)
{
  fd_entry_t *fd_table = get_process_fd_table();

  if (fd_table && fd >= 0 && fd < ir0_fd_span() && fd_table[fd].in_use &&
      fd_table[fd].is_devfs)
  {
    ensure_devfs_init();
    if (offset_out)
      *offset_out = fd_table[fd].offset;
    return fd_entry_devfs_node(&fd_table[fd]);
  }

  return NULL;
}

/* An O_PATH descriptor: read, write and their variants are EBADF. */
static int fd_is_path_only(int fd)
{
  fd_entry_t *fdt = get_process_fd_table();

  return fdt && fd >= 0 && fd < ir0_fd_span() && fdt[fd].in_use &&
         (fdt[fd].flags & IR0_O_PATH);
}

/* An AF_UNIX datagram socket: write(2) is send(2), one datagram per call. */
static int fd_is_unix_dgram(int fd)
{
  fd_entry_t *fdt;

  if (fd < 0 || fd >= ir0_fd_span())
    return 0;
  fdt = get_process_fd_table();
  return fdt && fdt[fd].in_use && fdt[fd].is_socket &&
	 sock_stream_is(fdt[fd].vfs_file) &&
	 sock_stream_type(fdt[fd].vfs_file) == IR0_SOCK_DGRAM;
}

int64_t sys_write(int fd, const void *buf, size_t count)
{
  if (!process_get_current())
    return -ESRCH;
  if (fd_is_path_only(fd))
    return -EBADF;
  /* Even an empty write sends an (empty) datagram, as on Linux. */
  if (fd_is_unix_dgram(fd))
    return sys_sendto(fd, buf, count, 0, NULL, 0);
  if (count == 0)
    return 0;  /* POSIX: write with count 0 returns 0 */
  if (!buf)
    return -EFAULT;

  /* Validate user buffer for regular files */
  char kernel_buf[PAGE_SIZE_4KB];
  const char *str = NULL;
  size_t copy_size = (count < sizeof(kernel_buf)) ? count : sizeof(kernel_buf);

  {
    devfs_node_t *node = devfs_node_from_fd(fd);
    fd_entry_t *fdt = get_process_fd_table();

    if (node)
    {
      if (node->fops && fdt && fd >= 0 && fd < ir0_fd_span() &&
          fdt[fd].in_use)
      {
        if (!node->fops->write)
          return -EINVAL;
        if (copy_from_user(kernel_buf, buf, copy_size) != 0)
          return -EFAULT;
        return node->fops->write(fdt[fd].vfs_file, kernel_buf, copy_size);
      }
      if (!node->ops || !node->ops->write)
        return -EBADF;
      if (copy_from_user(kernel_buf, buf, copy_size) != 0)
        return -EFAULT;
      if (fdt && fd >= 0 && fd < ir0_fd_span() &&
          fdt[fd].in_use &&
          devfs_is_ptmx_device(fdt[fd].dev_device_id))
        return devfs_pty_master_write(fdt[fd].vfs_file, kernel_buf,
                                      copy_size);
      return node->ops->write(&node->entry, kernel_buf, copy_size, 0);
    }
  }

  /* Handle regular file descriptors */
  fd_entry_t *fd_table = get_process_fd_table();
  if (fd >= STDIN_FILENO && fd <= STDERR_FILENO && !stdio_is_redirected(fd_table, fd))
  {
    if (fd == STDOUT_FILENO || fd == STDERR_FILENO)
    {
      /* The active graphical VT owns the framebuffer, including stdio's
       * fast path. Diagnostics remain available on the serial console. */
      if (dev_console_is_graphics())
      {
        if (copy_from_user(kernel_buf, buf, copy_size) != 0)
          return -EFAULT;
        return ir0_console_write_serial(kernel_buf, copy_size);
      }
      /* Unredirected stdio still goes to console backend. */
      if (copy_from_user(kernel_buf, buf, copy_size) != 0)
        return -EFAULT;
      str = kernel_buf;
      uint8_t color = (fd == STDERR_FILENO) ? 0x0C : 0x0F;
      {
	size_t done = 0;
	const size_t step = 64;

	/*
	 * Binary dumps (`cat /dev/hda`) can pin the CPU in putchar for
	 * minutes. Check SIGINT between chunks so Ctrl+C is not ignored.
	 */
	while (done < copy_size)
	{
	  size_t n = copy_size - done;

	  if (n > step)
	    n = step;
	  if (process_get_current() &&
	      signal_pending(process_get_current()))
	  {
	    if (done > 0)
	      return (int64_t)done;
	    return -ERESTARTSYS;
	  }
	  (void)ir0_console_write(str + done, n, color);
	  done += n;
	}
      }
      return (int64_t)copy_size;
    }
    return -EBADF;
  }
  if (!fd_table || fd < 0 || fd >= ir0_fd_span() || !fd_table[fd].in_use)
    return -EBADF;

  if (fd_table[fd].is_eventfd && fd_table[fd].vfs_file)
    return ir0_eventfd_write((struct ir0_eventfd *)fd_table[fd].vfs_file, buf, count,
			     (fd_table[fd].flags & O_NONBLOCK) != 0);

  /* AF_UNIX/TCP stream sockets: write(2) → sock_stream_send */
  if (fd_entry_socket(&fd_table[fd]) &&
      sock_stream_is(fd_table[fd].vfs_file))
  {
    struct sock_stream *ss = (struct sock_stream *)fd_table[fd].vfs_file;
    size_t total = 0;
    int nb = (fd_table[fd].flags & O_NONBLOCK) != 0;

    while (total < count)
    {
      size_t chunk = count - total;
      ssize_t n;

      if (chunk > sizeof(kernel_buf))
	chunk = sizeof(kernel_buf);
      if (copy_from_user(kernel_buf, (const char *)buf + total, chunk) != 0)
	return total > 0 ? (int64_t)total : -EFAULT;
      n = sock_stream_send(ss, kernel_buf, chunk);
      if (n < 0)
	return total > 0 ? (int64_t)total : n;
      if (n == 0)
      {
	if (nb)
	  return total > 0 ? (int64_t)total : -EAGAIN;
	if (signal_pending(process_get_current()))
	  return total > 0 ? (int64_t)total : -ERESTARTSYS;
	{
	  int64_t sleep_ret = syscall_sleep_ms_locked(20);

	  if (sleep_ret < 0)
	    return total > 0 ? (int64_t)total : sleep_ret;
	}
	continue;
      }
      total += (size_t)n;
    }
    return (int64_t)total;
  }

  /* Check if this is a pipe */
  if (fd_table[fd].is_pipe)
  {
    pipe_t *pipe = (pipe_t *)fd_table[fd].vfs_file;
    size_t total = 0;
    int ret;
    int nb = (fd_table[fd].flags & O_NONBLOCK) != 0;

    if (!pipe)
      return -EBADF;

    if (fd_table[fd].pipe_end != 1 &&
	(fd_table[fd].flags & O_ACCMODE) != O_RDWR)
      return -EBADF;

    /*
     * Linux pipe(7) / write(2): blocking write completes the full count
     * (atomic when count <= PIPE_BUF, else partial chunks + wait).
     * O_NONBLOCK may short-write after any progress.
     */
    while (total < count)
    {
      size_t chunk = count - total;
      size_t off = 0;

      if (chunk > sizeof(kernel_buf))
	chunk = sizeof(kernel_buf);
      if (copy_from_user(kernel_buf, (const char *)buf + total, chunk) != 0)
	return total > 0 ? (int64_t)total : -EFAULT;

      while (off < chunk)
      {
	ret = pipe_write(pipe, kernel_buf + off, chunk - off, count);
	if (ret > 0)
	{
	  off += (size_t)ret;
	  total += (size_t)ret;
	  pipe_wake_all(pipe);
	  continue;
	}
	if (ret == -EPIPE)
	{
	  /*
	   * Queue SIGPIPE unless SIG_IGN (Linux signal(7)). User handlers
	   * still get the signal; write returns -EPIPE if no bytes yet,
	   * else short success (Linux pipe_write keeps prior progress).
	   */
	  if (process_get_current() &&
	      !(process_get_current()->signal_ignored & SIGNAL_MASK(SIGPIPE)))
	    send_signal(process_get_current()->task.pid, SIGPIPE);
	  return total > 0 ? (int64_t)total : -EPIPE;
	}
	if (ret != -EAGAIN)
	  return total > 0 ? (int64_t)total : ret;
	if (nb)
	  return total > 0 ? (int64_t)total : -EAGAIN;
	if (pipe->readers <= 0)
	{
	  if (process_get_current() &&
	      !(process_get_current()->signal_ignored & SIGNAL_MASK(SIGPIPE)))
	    send_signal(process_get_current()->task.pid, SIGPIPE);
	  return total > 0 ? (int64_t)total : -EPIPE;
	}
	if (signal_pending(process_get_current()))
	  return total > 0 ? (int64_t)total : -ERESTARTSYS;
	{
	  /* An atomic write waits for room for all of it, else any. */
	  int wait_ret = pipe_wait(process_get_current(), pipe, 0,
				     count <= PIPE_BUF ? chunk - off : 1);

	  if (wait_ret == -ERESTARTSYS)
	    return total > 0 ? (int64_t)total : -ERESTARTSYS;
	  if (wait_ret != 0)
	    return total > 0 ? (int64_t)total : -EAGAIN;
	}
	if (signal_pending(process_get_current()))
	  return total > 0 ? (int64_t)total : -ERESTARTSYS;
      }
    }
    return (int64_t)total;
  }

  /* Check write permissions */
  {
    stat_t st;

    if (vfs_stat(fd_table[fd].path, &st) != 0 ||
        generic_permission(ir0_current_cred(), &st, ACCESS_WRITE) != 0)
      return -EACCES;
  }

  /* Use VFS file handle if available */
  if (fd_table[fd].vfs_file)
  {
    struct vfs_file *vfs_file = (struct vfs_file *)fd_table[fd].vfs_file;
    size_t total = 0;
    int ret;

    while (total < count)
    {
      size_t chunk = count - total;

      if (chunk > sizeof(kernel_buf))
        chunk = sizeof(kernel_buf);
      if (copy_from_user(kernel_buf, (const char *)buf + total, chunk) != 0)
        return total > 0 ? (int64_t)total : -EFAULT;
      ret = vfs_write(vfs_file, kernel_buf, chunk);
      if (ret < 0)
        return total > 0 ? (int64_t)total : ret;
      if (ret == 0)
        break;
      total += (size_t)ret;
      if ((size_t)ret < chunk)
        break;
    }
    fd_table[fd].offset = vfs_file->pos;
    return (int64_t)total;
  }

  return -EBADF;
}

/*
 * rw_check_iovec - Linux do_readv()/do_writev() before any I/O: the fd
 * first (EBADF), then import_iovec(): iovcnt 0 transfers nothing, a
 * negative count or one above UIO_MAXIOV is EINVAL, an unreadable array
 * EFAULT, and a length that is negative as ssize_t EINVAL. Returns 1 when
 * there is I/O to do, 0 for none, or -errno.
 */
static int rw_check_iovec(int fd, const struct iovec *iov, int iovcnt)
{
  fd_entry_t *fd_table = get_process_fd_table();
  int i;

  if (!fd_table || fd < 0 || fd >= ir0_fd_span() || !fd_table[fd].in_use ||
      (fd_table[fd].flags & IR0_O_PATH))
    return -EBADF;
  if (iovcnt == 0)
    return 0;
  if (iovcnt < 0 || iovcnt > IR0_UIO_MAXIOV)
    return -EINVAL;
  if (!iov || !access_ok(iov, (size_t)iovcnt * sizeof(struct iovec)))
    return -EFAULT;
  for (i = 0; i < iovcnt; i++)
  {
    struct iovec kiov;

    if (copy_from_user(&kiov, &iov[i], sizeof(kiov)) != 0)
      return -EFAULT;
    if ((int64_t)kiov.iov_len < 0)
      return -EINVAL;
    if (kiov.iov_len && !access_ok(kiov.iov_base, kiov.iov_len))
      return -EFAULT;
  }
  return 1;
}

/*
 * sys_writev - POSIX writev(2) via repeated sys_write.
 */
int64_t sys_writev(int fd, const struct iovec *iov, int iovcnt)
{
  int64_t total = 0;
  int i;

  int ok;

  if (!process_get_current())
    return -ESRCH;
  ok = rw_check_iovec(fd, iov, iovcnt);
  if (ok <= 0)
    return ok;

  for (i = 0; i < iovcnt; i++)
  {
    struct iovec kiov;
    int64_t ret;

    if (copy_from_user(&kiov, &iov[i], sizeof(kiov)) != 0)
      return total > 0 ? total : -EFAULT;
    if (kiov.iov_len == 0)
      continue;
    ret = sys_write(fd, kiov.iov_base, kiov.iov_len);
    if (ret < 0)
      return total > 0 ? total : ret;
    total += ret;
    if ((size_t)ret < kiov.iov_len)
      break;
  }

  return total;
}

int64_t sys_read(int fd, void *buf, size_t count)
{
  if (!process_get_current())
    return -ESRCH;
  if (fd_is_path_only(fd))
    return -EBADF;
  if (count == 0)
    return 0;  /* POSIX: read with count 0 returns 0 */
  if (!buf)
    return -EFAULT;

  /* Process-local pseudo_fs binds (/proc|/sys) — real fd_table slots. */
  if (fd >= 0 && fd < ir0_fd_span())
  {
    fd_entry_t *fdt = get_process_fd_table();

    if (fdt && fdt[fd].in_use && (fdt[fd].flags & O_DIRECTORY) &&
	!fdt[fd].is_pipe && !fdt[fd].is_socket)
    {
      /* Directory fds (incl. O_DIRECTORY opens) are not readable via read(2). */
      return -EISDIR;
    }

  }

  /* /dev: bound fd_table slot (is_devfs) */
  {
    off_t read_off = 0;
    devfs_node_t *node = devfs_resolve_read_fd(fd, &read_off);
    fd_entry_t *fd_table = get_process_fd_table();

    if (node)
    {
      char kernel_read_buf[PAGE_SIZE_4KB];
      size_t read_size = (count < sizeof(kernel_read_buf)) ? count : sizeof(kernel_read_buf);
      int ret;

      if (fd_table && fd >= 0 && fd < ir0_fd_span() &&
	  fd_table[fd].in_use &&
	  devfs_is_ptmx_device(fd_table[fd].dev_device_id))
      {
	int nb = (fd_table[fd].flags & IR0_O_NONBLOCK) ? 1 : 0;

	for (;;)
	{
	  ret = (int)devfs_pty_master_read(fd_table[fd].vfs_file,
					   kernel_read_buf, read_size);
	  if (ret != 0 || nb ||
	      devfs_pty_master_can_read(fd_table[fd].vfs_file))
	    break;
	  if (signal_pending(process_get_current()))
	    return -ERESTARTSYS;
	  {
	    int64_t sleep_ret = syscall_sleep_ms_locked(20);

	    if (sleep_ret < 0)
	      return sleep_ret;
	  }
	}
      }
      else if (fd_table && fd >= 0 && fd < ir0_fd_span() &&
	  fd_table[fd].in_use && fd_table[fd].vfs_file &&
	  devfs_node_wants_text_snap(fd_table[fd].dev_device_id))
      {
	ret = (int)devfs_text_snap_read(
		(const devfs_text_snap_t *)fd_table[fd].vfs_file,
		kernel_read_buf, read_size, read_off);
      }
      else if (node->fops && node->fops->read && fd_table && fd >= 0 &&
	       fd < ir0_fd_span() && fd_table[fd].in_use)
      {
	int nb = (fd_table[fd].flags & IR0_O_NONBLOCK) ? 1 : 0;

	/* -EAGAIN is "empty": a blocking read sleeps and asks again. */
	for (;;)
	{
	  int64_t r = node->fops->read(fd_table[fd].vfs_file, kernel_read_buf,
				       read_size, nb);

	  if (r != -EAGAIN || nb)
	  {
	    ret = (int)r;
	    break;
	  }
	  if (signal_pending(process_get_current()))
	    return -ERESTARTSYS;
	  {
	    int64_t sleep_ret = syscall_sleep_ms_locked(20);

	    if (sleep_ret < 0)
	      return sleep_ret;
	  }
	}
      }
      else
      {
	if (!node->ops || !node->ops->read)
	  return -EBADF;
	{
	  int nb = (fd_table && fd >= 0 && fd < ir0_fd_span() &&
		    fd_table[fd].in_use &&
		    (fd_table[fd].flags & IR0_O_NONBLOCK)) ? 1 : 0;

	  for (;;)
	  {
	    devfs_set_read_nonblock(nb);
	    ret = node->ops->read(&node->entry, kernel_read_buf, read_size, read_off);
	    devfs_set_read_nonblock(0);
	    if (ret != 0 || nb || !node->ops->can_read ||
	        node->ops->can_read(&node->entry, process_get_current()->task.pid))
	      break;
	    if (signal_pending(process_get_current()))
	      return -ERESTARTSYS;
	    {
	      int64_t sleep_ret = syscall_sleep_ms_locked(20);

	      if (sleep_ret < 0)
	        return sleep_ret;
	    }
	  }
	}
      }
      if (ret > 0)
      {
        if (copy_to_user(buf, kernel_read_buf, (size_t)ret) != 0)
          return -EFAULT;
        if (fd_table && fd >= 0 && fd < ir0_fd_span() && fd_table[fd].in_use)
          fd_table[fd].offset += ret;
        if (fd == STDIN_FILENO)
        {
          d1_12_read_diag_kcopy(ret, count, kernel_read_buf, (size_t)ret);
          ir0_tty_smoke_read_return(fd, ret);
        }
      }
      else if (fd == STDIN_FILENO)
      {
        ir0_tty_smoke_read_return(fd, ret);
      }
      return ret;
    }
  }

  /* Handle regular file descriptors */
  fd_entry_t *fd_table = get_process_fd_table();
  if (fd >= STDIN_FILENO && fd <= STDERR_FILENO && !stdio_is_redirected(fd_table, fd))
  {
    if (fd != STDIN_FILENO)
      return -EBADF;
    {
      int64_t ret = syscalls_read_stdio_stdin(buf, count);

      ir0_tty_smoke_read_return(STDIN_FILENO, ret);
      return ret;
    }
  }
  if (!fd_table || fd < 0 || fd >= ir0_fd_span() || !fd_table[fd].in_use)
    return -EBADF;

  if (fd_table[fd].is_eventfd && fd_table[fd].vfs_file)
    return ir0_eventfd_read((struct ir0_eventfd *)fd_table[fd].vfs_file, buf, count,
			    (fd_table[fd].flags & O_NONBLOCK) != 0);
  if (fd_table[fd].is_timerfd && fd_table[fd].vfs_file)
    return ir0_timerfd_read((struct ir0_timerfd *)fd_table[fd].vfs_file, buf, count,
			    (fd_table[fd].flags & O_NONBLOCK) != 0);

  /* AF_UNIX/TCP stream sockets: read(2) → sock_stream_recv (blocking). */
  if (fd_table[fd].is_socket && fd_table[fd].vfs_file &&
      sock_stream_is(fd_table[fd].vfs_file))
  {
    struct sock_stream *ss = (struct sock_stream *)fd_table[fd].vfs_file;
    int nb = (fd_table[fd].flags & O_NONBLOCK) != 0;
    ssize_t n;

    /*
     * sock_stream_recv_user() dequeues only what reached @buf, so a bad
     * destination fails with -EFAULT and the bytes stay queued.
     */
    for (;;)
    {
      n = sock_stream_recv_user(ss, buf, count, 0, NULL);
      if (n != -EAGAIN)
	break;
      if (nb)
	return -EAGAIN;
      if (signal_pending(process_get_current()))
	return -ERESTARTSYS;
      {
	int64_t sleep_ret = syscall_sleep_ms_locked(20);

	if (sleep_ret < 0)
	  return sleep_ret;
      }
    }
    return n;
  }

  /* Check if this is a pipe */
  if (fd_table[fd].is_pipe)
  {
    pipe_t *pipe = (pipe_t *)fd_table[fd].vfs_file;
    char kernel_read_buf[PAGE_SIZE_4KB];
    size_t total = 0;
    int ret;

    if (!pipe)
      return -EBADF;

    if (fd_table[fd].pipe_end != 0)
      return -EBADF;

    /*
     * Linux pipe_read(): take what is queued, up to @count, and block
     * only while nothing was read. A packet pipe returns one packet.
     */
    for (;;)
    {
      size_t read_size = count - total;

      if (read_size > sizeof(kernel_read_buf))
        read_size = sizeof(kernel_read_buf);
      ret = pipe_read(pipe, kernel_read_buf, read_size);
      if (ret > 0)
      {
        pipe_wake_all(pipe);
        if (copy_to_user((char *)buf + total, kernel_read_buf, (size_t)ret) != 0)
        {
          /*
           * pipe_read already consumed the bytes. Put them back so a
           * bad user pointer does not drop the pipe contents. Linux
           * copies into the user buffer before advancing the ring.
           */
          pipe_unread(pipe, kernel_read_buf, (size_t)ret);
          return total > 0 ? (int64_t)total : -EFAULT;
        }
        total += (size_t)ret;
        if (total < count && (size_t)ret == read_size && !pipe->packet)
          continue;
        return (int64_t)total;
      }
      if (total > 0)
        return (int64_t)total;
      if (ret == 0)
        return 0;
      if (ret != -EAGAIN)
        return ret;
      if (fd_table[fd].flags & O_NONBLOCK)
        return -EAGAIN;
      /*
       * No "writers are gone, report EOF" shortcut here. This runs after
       * pipe_read() already released the pipe, so the task can be preempted
       * in between: the writer then fills the buffer and exits, and the
       * shortcut sees writers==0 and returns EOF while the bytes it just
       * wrote are still queued. Looping back into pipe_read() decides both
       * cases together, as Linux pipe_read does under the pipe mutex —
       * buffered data first, EOF only on an empty pipe with no writers.
       */
      if (signal_pending(process_get_current()))
        return -ERESTARTSYS;
      {
	int wait_ret = pipe_wait(process_get_current(), pipe, 1, 0);

	if (wait_ret == -ERESTARTSYS)
	  return -ERESTARTSYS;
	if (wait_ret != 0)
	  return -EAGAIN;
      }
      if (signal_pending(process_get_current()))
        return -ERESTARTSYS;
    }
  }

  /* Check read permissions */
  {
    stat_t st;

    if (vfs_stat(fd_table[fd].path, &st) != 0 ||
        generic_permission(ir0_current_cred(), &st, ACCESS_READ) != 0)
      return -EACCES;
  }

  /* Use VFS file handle if available */
  if (fd_table[fd].vfs_file)
  {
    char kernel_read_buf[PAGE_SIZE_4KB];
    struct vfs_file *vfs_file = (struct vfs_file *)fd_table[fd].vfs_file;
    size_t total = 0;
    int ret;

    while (total < count)
    {
      size_t chunk = count - total;
      off_t pos_before;

      if (chunk > sizeof(kernel_read_buf))
        chunk = sizeof(kernel_read_buf);
      /* A failed copy_to_user() rewinds f_pos (Linux read(2) contract). */
      pos_before = vfs_file->pos;
      ret = vfs_read(vfs_file, kernel_read_buf, chunk);
      if (ret < 0)
        return total > 0 ? (int64_t)total : ret;
      if (ret == 0)
        break;
      if (copy_to_user((char *)buf + total, kernel_read_buf, (size_t)ret) != 0)
      {
        fd_table[fd].offset = (uint64_t)pos_before;
        vfs_file->pos = pos_before;
        return total > 0 ? (int64_t)total : -EFAULT;
      }
      total += (size_t)ret;
      if ((size_t)ret < chunk)
        break;
    }
    fd_table[fd].offset = vfs_file->pos;
    return (int64_t)total;
  }

  return -EBADF;
}

/*
 * sys_readv - POSIX readv(2) via repeated sys_read (mirror of sys_writev).
 */
int64_t sys_readv(int fd, const struct iovec *iov, int iovcnt)
{
  int64_t total = 0;
  int i;

  int ok;

  if (!process_get_current())
    return -ESRCH;
  ok = rw_check_iovec(fd, iov, iovcnt);
  if (ok <= 0)
    return ok;

  for (i = 0; i < iovcnt; i++)
  {
    struct iovec kiov;
    int64_t ret;

    /* Linux stream readv(2) blocks only until some data is available.  Once
     * progress exists, do not block merely because an earlier iovec happened
     * to fill exactly; X11 setup replies commonly arrive fragmented here. */
    if (total > 0)
    {
      fd_entry_t *table = get_process_fd_table();

      if (table && fd >= 0 && fd < ir0_fd_span() &&
          table[fd].in_use && table[fd].is_socket &&
          !fd_can_read_for(process_get_current(), fd))
        break;
    }

    if (copy_from_user(&kiov, &iov[i], sizeof(kiov)) != 0)
      return total > 0 ? total : -EFAULT;
    if (kiov.iov_len == 0)
      continue;
    ret = sys_read(fd, kiov.iov_base, kiov.iov_len);
    if (ret < 0)
      return total > 0 ? total : ret;
    total += ret;
    if ((size_t)ret < kiov.iov_len)
      break;
  }

  return total;
}

/*
 * The open file behind @e for pread64/pwrite64, or NULL when the fd has no
 * file position (pipes, sockets, eventfd, timerfd, epoll, devices, pseudo
 * files, memfd): Linux returns ESPIPE for those (no FMODE_PREAD).
 */
static struct vfs_file *fs_rw_positional_file(const fd_entry_t *e)
{
  if (e->is_pipe || e->is_socket || e->is_epoll ||
      e->is_memfd || e->is_eventfd || e->is_timerfd || e->is_devfs)
    return NULL;
  return (struct vfs_file *)e->vfs_file;
}

/* pread64(2): read at @offset without moving the file position. */
int64_t sys_pread64(int fd, void *buf, size_t count, off_t offset)
{
  char *kbuf;
  struct vfs_file *f;
  ir0_fd_t h;
  size_t total = 0;
  int64_t ret;

  if (!process_get_current())
    return -ESRCH;
  ret = ir0_fd_get(process_get_current(), fd, &h);
  if (ret != 0)
    return ret;
  f = fs_rw_positional_file(h.entry);
  if (!f)
    ret = -ESPIPE;
  else if (offset < 0)
    ret = -EINVAL;
  else if ((h.entry->flags & IR0_O_ACCMODE) == IR0_O_WRONLY)
    ret = -EBADF;
  if (ret != 0 || count == 0)
    goto out;

  kbuf = kmalloc(PAGE_SIZE_4KB);
  if (!kbuf)
  {
    ret = -ENOMEM;
    goto out;
  }
  while (total < count)
  {
    size_t chunk = count - total;
    int n;

    if (chunk > PAGE_SIZE_4KB)
      chunk = PAGE_SIZE_4KB;
    n = vfs_pread(f, kbuf, chunk, offset + (off_t)total);
    if (n < 0)
    {
      ret = n;
      break;
    }
    if (n > 0 && copy_to_user((char *)buf + total, kbuf, (size_t)n) != 0)
    {
      ret = -EFAULT;
      break;
    }
    total += (size_t)n;
    if ((size_t)n < chunk)
      break;
  }
  kfree(kbuf);
  if (total > 0)
    ret = (int64_t)total;
out:
  ir0_fd_put(&h);
  return ret;
}

/* pwrite64(2): write at @offset without moving the file position. */
int64_t sys_pwrite64(int fd, const void *buf, size_t count, off_t offset)
{
  char *kbuf;
  struct vfs_file *f;
  ir0_fd_t h;
  size_t total = 0;
  int64_t ret;

  if (!process_get_current())
    return -ESRCH;
  ret = ir0_fd_get(process_get_current(), fd, &h);
  if (ret != 0)
    return ret;
  f = fs_rw_positional_file(h.entry);
  if (!f)
    ret = -ESPIPE;
  else if (offset < 0)
    ret = -EINVAL;
  else if ((h.entry->flags & IR0_O_ACCMODE) == IR0_O_RDONLY)
    ret = -EBADF;
  if (ret != 0 || count == 0)
    goto out;

  kbuf = kmalloc(PAGE_SIZE_4KB);
  if (!kbuf)
  {
    ret = -ENOMEM;
    goto out;
  }
  while (total < count)
  {
    size_t chunk = count - total;
    int n;

    if (chunk > PAGE_SIZE_4KB)
      chunk = PAGE_SIZE_4KB;
    if (copy_from_user(kbuf, (const char *)buf + total, chunk) != 0)
    {
      ret = -EFAULT;
      break;
    }
    n = vfs_pwrite(f, kbuf, chunk, offset + (off_t)total);
    if (n < 0)
    {
      ret = n;
      break;
    }
    total += (size_t)n;
    if ((size_t)n < chunk)
      break;
  }
  kfree(kbuf);
  if (total > 0)
    ret = (int64_t)total;
out:
  ir0_fd_put(&h);
  return ret;
}
