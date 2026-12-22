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
#include <ir0/kmem.h>
#include <ir0/poll.h>
#include <ir0/uio.h>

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
  struct iov_iter to;
  struct iovec iov;

  if (count && !access_ok(buf, count))
    return -EFAULT;
  if (count > MAX_RW_COUNT)
    count = MAX_RW_COUNT;
  if (f->op->read)
    return f->op->read(f, buf, count);
  if (!f->op->read_iter)
    return -EINVAL;
  iov_iter_init_one(&to, &iov, buf, count);
  return f->op->read_iter(f, &to);
}

static int64_t file_write(struct file *f, const void *buf, size_t count)
{
  struct iov_iter from;
  struct iovec iov;

  if (count && !access_ok(buf, count))
    return -EFAULT;
  if (count > MAX_RW_COUNT)
    count = MAX_RW_COUNT;
  if (f->op->write)
    return f->op->write(f, buf, count);
  if (!f->op->write_iter)
    return -EINVAL;
  iov_iter_init_one(&from, &iov, (void *)buf, count);
  return f->op->write_iter(f, &from);
}

int64_t sys_read(int fd, void *buf, size_t count)
{
  struct file *f __free(fput) = fget_read(fd);
  int64_t ret;

  if (!f)
    return -EBADF;
  ret = task_io_account(file_read(f, buf, count), 0);
  ir0_tty_smoke_read_return(fd, ret);
  return ret;
}

int64_t sys_write(int fd, const void *buf, size_t count)
{
  struct file *f __free(fput) = fget_write(fd);

  return f ? task_io_account(file_write(f, buf, count), 1) : -EBADF;
}

/*
 * A read of @f now would sleep. Linux blocks only until there is something:
 * once a buffer of readv(2) is full, what has not arrived is for the next call.
 */
static int file_read_would_block(struct file *f)
{
  return !(file_poll(f) & (POLLIN | POLLHUP));
}

/* Linux do_loop_readv_writev(): an operation for each buffer. */
static int64_t file_rw_loop(struct file *f, struct iov_iter *i, int write)
{
  int64_t total = 0;
  int64_t ret;

  for (; i->nr_segs; i->iov++, i->nr_segs--)
  {
    const struct iovec *iov = i->iov;

    if (iov->iov_len == 0)
      continue;
    if (!write && total > 0 && file_read_would_block(f))
      break;
    ret = write ? file_write(f, iov->iov_base, iov->iov_len)
                : file_read(f, iov->iov_base, iov->iov_len);
    if (ret < 0)
      return total > 0 ? total : ret;
    total += ret;
    if ((size_t)ret < iov->iov_len)
      break;
  }
  return total;
}

int64_t sys_writev(int fd, const struct iovec *uvec, int iovcnt)
{
  struct file *f __free(fput) = fget_write(fd);
  struct iovec fast[UIO_FASTIOV];
  struct iovec *iov = fast;
  struct iov_iter from;
  int64_t ret;

  if (!f)
    return -EBADF;
  ret = import_iovec(uvec, (size_t)iovcnt, &iov, &from);
  if (ret < 0)
    return ret;
  if (iov_iter_count(&from) == 0)
    ret = 0;
  else if (f->op->write_iter)
    ret = f->op->write_iter(f, &from);
  else
    ret = file_rw_loop(f, &from, 1);
  kfree(iov);
  return task_io_account(ret, 1);
}

int64_t sys_readv(int fd, const struct iovec *uvec, int iovcnt)
{
  struct file *f __free(fput) = fget_read(fd);
  struct iovec fast[UIO_FASTIOV];
  struct iovec *iov = fast;
  struct iov_iter to;
  int64_t ret;

  if (!f)
    return -EBADF;
  ret = import_iovec(uvec, (size_t)iovcnt, &iov, &to);
  if (ret < 0)
    return ret;
  if (iov_iter_count(&to) == 0)
    ret = 0;
  else if (f->op->read_iter)
    ret = f->op->read_iter(f, &to);
  else
    ret = file_rw_loop(f, &to, 0);
  kfree(iov);
  return task_io_account(ret, 0);
}

/* pread64(2): read at @offset without moving the file position. */
static int64_t file_pread64(int fd, void *buf, size_t count, off_t offset)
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
  if (!f && !file->op->pread)
    return -ESPIPE;
  if (!file_readable(file))
    return -EBADF;
  if (!f)
  {
    if (count && !access_ok(buf, count))
      return -EFAULT;
    return file->op->pread(file, buf, count, (uint64_t)offset);
  }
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

int64_t sys_pread64(int fd, void *buf, size_t count, off_t offset)
{
  return task_io_account(file_pread64(fd, buf, count, offset), 0);
}

/* pwrite64(2): write at @offset without moving the file position. */
static int64_t file_pwrite64(int fd, const void *buf, size_t count,
                             off_t offset)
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
  if (!f && !file->op->pwrite)
    return -ESPIPE;
  if (!file_writable(file))
    return -EBADF;
  if (!f)
  {
    if (count && !access_ok(buf, count))
      return -EFAULT;
    return file->op->pwrite(file, buf, count, (uint64_t)offset);
  }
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

int64_t sys_pwrite64(int fd, const void *buf, size_t count, off_t offset)
{
  return task_io_account(file_pwrite64(fd, buf, count, offset), 1);
}
