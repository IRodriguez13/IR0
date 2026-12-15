/* SPDX-License-Identifier: GPL-3.0-only */
/**
 * IR0 Kernel — Core system software
 * Copyright (C) 2026  Iván Rodriguez
 *
 * File: rw_sys.c
 * Description: read/write/readv/writev syscalls.
 */

#include "fs_syscalls_internal.h"
#include <ir0/inode.h>
#include <ir0/file.h>
#include <ir0/memfd.h>
#include <ir0/poll.h>

/*
 * Linux ksys_read() and ksys_write(): a descriptor of that access mode, or
 * EBADF. An O_PATH file does no I/O.
 */
static struct file *fget_read(int fd)
{
  struct file *f = fget(fd);

  if (f && ((f->flags & IR0_O_PATH) || !file_readable(f)))
  {
    fput(f);
    return NULL;
  }
  return f;
}

static struct file *fget_write(int fd)
{
  struct file *f = fget(fd);

  if (f && ((f->flags & IR0_O_PATH) || !file_writable(f)))
  {
    fput(f);
    return NULL;
  }
  return f;
}

static int64_t file_read(struct file *f, void *buf, size_t count)
{
  if (count && !access_ok(buf, count))
    return -EFAULT;
  if (!f->op->read)
    return -EINVAL;
  file_lock_kernel(f);
  return f->op->read(f, buf, count);
}

static int64_t file_write(struct file *f, const void *buf, size_t count)
{
  if (count && !access_ok(buf, count))
    return -EFAULT;
  if (!f->op->write)
    return -EINVAL;
  file_lock_kernel(f);
  return f->op->write(f, buf, count);
}

int64_t sys_read(int fd, void *buf, size_t count)
{
  struct file *f __free(fput) = fget_read(fd);
  int64_t ret;

  if (!f)
    return -EBADF;
  ret = file_read(f, buf, count);
  ir0_tty_smoke_read_return(fd, ret);
  return ret;
}

int64_t sys_write(int fd, const void *buf, size_t count)
{
  struct file *f __free(fput) = fget_write(fd);

  return f ? file_write(f, buf, count) : -EBADF;
}

/*
 * Linux import_iovec(), before any I/O: iovcnt 0 transfers nothing, a
 * negative count or one above UIO_MAXIOV is EINVAL, an unreadable array
 * EFAULT, and a length that is negative as ssize_t EINVAL. Returns 1 when
 * there is I/O to do, 0 for none, or -errno.
 */
static int rw_check_iovec(const struct iovec *iov, int iovcnt)
{
  int i;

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

int64_t sys_writev(int fd, const struct iovec *iov, int iovcnt)
{
  struct file *f __free(fput) = fget_write(fd);
  int64_t total = 0;
  int64_t ret;
  int i;

  if (!f)
    return -EBADF;
  ret = rw_check_iovec(iov, iovcnt);
  if (ret <= 0)
    return ret;

  for (i = 0; i < iovcnt; i++)
  {
    struct iovec kiov;

    if (copy_from_user(&kiov, &iov[i], sizeof(kiov)) != 0)
      return total > 0 ? total : -EFAULT;
    if (kiov.iov_len == 0)
      continue;
    ret = file_write(f, kiov.iov_base, kiov.iov_len);
    if (ret < 0)
      return total > 0 ? total : ret;
    total += ret;
    if ((size_t)ret < kiov.iov_len)
      break;
  }
  return total;
}

/*
 * A read of @f now would sleep. Files with a size never do: they reach their
 * end instead.
 */
static int file_read_would_block(struct file *f)
{
  if (file_is(f, FILE_VFS) || file_is(f, FILE_MEMFD))
    return 0;
  return !(file_poll(f) & (POLLIN | POLLHUP));
}

int64_t sys_readv(int fd, const struct iovec *iov, int iovcnt)
{
  struct file *f __free(fput) = fget_read(fd);
  int64_t total = 0;
  int64_t ret;
  int i;

  if (!f)
    return -EBADF;
  ret = rw_check_iovec(iov, iovcnt);
  if (ret <= 0)
    return ret;

  for (i = 0; i < iovcnt; i++)
  {
    struct iovec kiov;

    if (copy_from_user(&kiov, &iov[i], sizeof(kiov)) != 0)
      return total > 0 ? total : -EFAULT;
    if (kiov.iov_len == 0)
      continue;
    /*
     * Linux blocks only until there is something: with the buffers before
     * this one full, what has not arrived yet is for the next call.
     */
    if (total > 0 && file_read_would_block(f))
      break;
    ret = file_read(f, kiov.iov_base, kiov.iov_len);
    if (ret < 0)
      return total > 0 ? total : ret;
    total += ret;
    if ((size_t)ret < kiov.iov_len)
      break;
  }
  return total;
}

/* pread64(2): read at @offset without moving the file position. */
int64_t sys_pread64(int fd, void *buf, size_t count, off_t offset)
{
  struct file *file __free(fput) = fget(fd);
  char *kbuf;
  struct vfs_file *f;
  size_t total = 0;
  int64_t ret = 0;

  if (offset < 0)
    return -EINVAL;
  if (!file || (file->flags & IR0_O_PATH))
    return -EBADF;
  f = file_vfs(file);
  /* Linux: no FMODE_PREAD is ESPIPE, before the access mode. */
  if (!f && !file_is(file, FILE_MEMFD))
    return -ESPIPE;
  if (!file_readable(file))
    return -EBADF;
  file_lock_kernel(file);
  if (file_is(file, FILE_MEMFD))
    return ir0_memfd_pread(file->private_data, buf, count, (uint64_t)offset);
  if (count == 0)
    return 0;

  kbuf = kmalloc(PAGE_SIZE_4KB);
  if (!kbuf)
    return -ENOMEM;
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
  return ret;
}

/* pwrite64(2): write at @offset without moving the file position. */
int64_t sys_pwrite64(int fd, const void *buf, size_t count, off_t offset)
{
  struct file *file __free(fput) = fget(fd);
  char *kbuf;
  struct vfs_file *f;
  size_t total = 0;
  int64_t ret = 0;

  if (offset < 0)
    return -EINVAL;
  if (!file || (file->flags & IR0_O_PATH))
    return -EBADF;
  f = file_vfs(file);
  /* Linux: no FMODE_PREAD is ESPIPE, before the access mode. */
  if (!f && !file_is(file, FILE_MEMFD))
    return -ESPIPE;
  if (!file_writable(file))
    return -EBADF;
  file_lock_kernel(file);
  if (file_is(file, FILE_MEMFD))
    return ir0_memfd_pwrite(file->private_data, buf, count, (uint64_t)offset);
  if (count == 0)
    return 0;

  kbuf = kmalloc(PAGE_SIZE_4KB);
  if (!kbuf)
    return -ENOMEM;
  inode_lock(f->inode);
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
  inode_unlock(f->inode);
  kfree(kbuf);
  if (total > 0)
    ret = (int64_t)total;
  return ret;
}
