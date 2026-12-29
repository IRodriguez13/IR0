/* SPDX-License-Identifier: GPL-3.0-only */
/**
 * IR0 Kernel — Core system software
 * Copyright (C) 2026  Iván Rodriguez
 *
 * File: rw_sys.c
 * Description: read/write/readv/writev syscalls.
 */

#include "fs_syscalls_internal.h"
#include "fs_path_syscalls.h"
#include <ir0/inode.h>
#include <ir0/file.h>
#include <ir0/kmem.h>
#include <ir0/poll.h>
#include <ir0/uio.h>

/* Linux RWF_*: the preadv2(2) and pwritev2(2) flags honoured here. */
#define RWF_HIPRI 0x1
#define RWF_DSYNC 0x2
#define RWF_SYNC 0x4
#define RWF_KNOWN (RWF_HIPRI | RWF_DSYNC | RWF_SYNC)
/* What sendfile(2) and copy_file_range(2) move at a time. */
#define COPY_CHUNK (16 * PAGE_SIZE_4KB)

/*
 * Linux ksys_read() and ksys_write(): a descriptor of that access mode, or
 * EBADF. An O_PATH file does no I/O.
 */
static struct fd fdget_read(int fd)
{
  struct fd f = fdget(fd);

  if (f.word && ((fd_file(f)->flags & IR0_O_PATH) || !file_readable(fd_file(f))))
  {
    fdput(f);
    return (struct fd){ 0 };
  }
  return f;
}

static struct fd fdget_write(int fd)
{
  struct fd f = fdget(fd);

  if (f.word && ((fd_file(f)->flags & IR0_O_PATH) || !file_writable(fd_file(f))))
  {
    fdput(f);
    return (struct fd){ 0 };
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
  struct fd f_fd __free(fdput) = fdget_read(fd);
  struct file *f = fd_file(f_fd);
  int64_t ret;

  if (!f)
    return -EBADF;
  ret = task_io_account(file_read(f, buf, count), 0);
  ir0_tty_smoke_read_return(fd, ret);
  return ret;
}

int64_t sys_write(int fd, const void *buf, size_t count)
{
  struct fd f_fd __free(fdput) = fdget_write(fd);
  struct file *f = fd_file(f_fd);

  return f ? task_io_account(file_write(f, buf, count), 1) : -EBADF;
}

/*
 * A read of @f now would sleep. Linux blocks only until there is something:
 * once a buffer of readv(2) is full, what has not arrived is for the next call.
 */
static int file_read_would_block(struct file *f)
{
  return !(file_poll(f, NULL) & (POLLIN | POLLHUP));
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
  struct fd f_fd __free(fdput) = fdget_write(fd);
  struct file *f = fd_file(f_fd);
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
  struct fd f_fd __free(fdput) = fdget_read(fd);
  struct file *f = fd_file(f_fd);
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
  struct fd file_fd __free(fdput) = fdget(fd);
  struct file *file = fd_file(file_fd);
  char *kbuf;
  struct vfs_file *f;
  struct iov_iter to;
  struct iovec iov;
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
  if (count > MAX_RW_COUNT)
    count = MAX_RW_COUNT;

  iov_iter_init_one(&to, &iov, buf, count);
  ret = vfs_read_iter(f, &to, offset, &total);
  if (ret != -EAGAIN)
    return total > 0 ? (int64_t)total : ret;
  ret = 0;
  kbuf = kmalloc(PAGE_SIZE_4KB);
  if (!kbuf)
    return total > 0 ? (int64_t)total : -ENOMEM;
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
  struct fd file_fd __free(fdput) = fdget(fd);
  struct file *file = fd_file(file_fd);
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

/* Linux do_preadv() and do_pwritev(): the buffers in turn from @pos on. */
static int64_t file_prw_vec(int fd, const struct iovec *uvec, int iovcnt,
                            off_t pos, int write)
{
  struct iovec fast[UIO_FASTIOV];
  struct iovec *iov = fast;
  struct iov_iter it;
  int64_t total = 0;
  int64_t ret;
  size_t k;

  if (pos < 0)
    return -EINVAL;
  ret = import_iovec(uvec, (size_t)iovcnt, &iov, &it);
  if (ret < 0)
    return ret;
  for (k = 0; k < it.nr_segs; k++)
  {
    const struct iovec *v = &it.iov[k];

    ret = write ? file_pwrite64(fd, v->iov_base, v->iov_len, pos + total)
                : file_pread64(fd, v->iov_base, v->iov_len, pos + total);
    if (ret < 0)
    {
      if (total == 0)
        total = ret;
      break;
    }
    total += ret;
    if ((size_t)ret < v->iov_len)
      break;
  }
  kfree(iov);
  return total;
}

/* On 64-bit Linux the offset is pos_l whole; pos_h is not used. */
int64_t sys_preadv(int fd, const struct iovec *uvec, int iovcnt,
                   unsigned long pos_l, unsigned long pos_h)
{
  (void)pos_h;
  return task_io_account(file_prw_vec(fd, uvec, iovcnt, (off_t)pos_l, 0), 0);
}

int64_t sys_pwritev(int fd, const struct iovec *uvec, int iovcnt,
                    unsigned long pos_l, unsigned long pos_h)
{
  (void)pos_h;
  return task_io_account(file_prw_vec(fd, uvec, iovcnt, (off_t)pos_l, 1), 1);
}

/* An offset of -1 is the file position, as readv(2) and writev(2). */
int64_t sys_preadv2(int fd, const struct iovec *uvec, int iovcnt,
                    unsigned long pos_l, unsigned long pos_h, int flags)
{
  if (flags & ~RWF_KNOWN)
    return -EOPNOTSUPP;
  if ((off_t)pos_l == -1)
    return sys_readv(fd, uvec, iovcnt);
  return sys_preadv(fd, uvec, iovcnt, pos_l, pos_h);
}

int64_t sys_pwritev2(int fd, const struct iovec *uvec, int iovcnt,
                     unsigned long pos_l, unsigned long pos_h, int flags)
{
  int64_t ret;

  if (flags & ~RWF_KNOWN)
    return -EOPNOTSUPP;
  if ((off_t)pos_l == -1)
    ret = sys_writev(fd, uvec, iovcnt);
  else
    ret = sys_pwritev(fd, uvec, iovcnt, pos_l, pos_h);
  if (ret > 0 && (flags & (RWF_DSYNC | RWF_SYNC)))
  {
    int64_t rc = sys_fsync(fd);

    if (rc < 0)
      return rc;
  }
  return ret;
}

/*
 * Move what @in holds from @pos to the writer @out, which takes kernel
 * buffers through its write_iter(). @out_pos: write there (a regular
 * file), or NULL for wherever @out writes. Bytes moved, or -errno when
 * none were.
 */
static int64_t file_copy(struct vfs_file *in, off_t pos, struct file *out,
                         struct vfs_file *out_vf, off_t out_pos, size_t count)
{
  char *kbuf = kmalloc(COPY_CHUNK);
  int64_t total = 0;
  int64_t ret = 0;

  if (!kbuf)
    return -ENOMEM;
  if (count > MAX_RW_COUNT)
    count = MAX_RW_COUNT;
  while ((size_t)total < count)
  {
    size_t chunk = count - (size_t)total;
    struct iov_iter it;
    struct iovec iov;
    int n;

    if (chunk > COPY_CHUNK)
      chunk = COPY_CHUNK;
    n = vfs_pread(in, kbuf, chunk, pos + total);
    if (n <= 0)
    {
      ret = n;
      break;
    }
    if (out_vf)
    {
      inode_lock(out_vf->inode);
      ret = vfs_pwrite(out_vf, kbuf, (size_t)n, out_pos + total);
      inode_unlock(out_vf->inode);
    }
    else
    {
      iov_iter_kvec(&it, &iov, kbuf, (size_t)n);
      ret = out->op->write_iter(out, &it);
    }
    if (ret <= 0)
      break;
    total += ret;
    if (ret < n)
      break;
  }
  kfree(kbuf);
  return total > 0 ? total : ret;
}

/* Both directions of a copy count, as in Linux do_sendfile(). */
static int64_t copy_account(int64_t ret)
{
  return task_io_account(task_io_account(ret, 0), 1);
}

/*
 * sendfile(2): from a regular file to any writer. With @offset it reads
 * there and moves *@offset; without, at and past the file position.
 */
int64_t do_sendfile(int out_fd, int in_fd, off_t *offset, size_t count)
{
  struct fd fin __free(fdput) = fdget_read(in_fd);
  struct file *in = fd_file(fin);
  struct fd fout __free(fdput) = fdget_write(out_fd);
  struct file *out = fd_file(fout);
  struct vfs_file *vf;
  int64_t ret;
  off_t pos;

  if (!in || !out)
    return -EBADF;
  vf = file_vfs(in);
  if (!vf || !out->op->write_iter || (out->flags & O_APPEND))
    return -EINVAL;
  if (offset)
  {
    pos = *offset;
    if (pos < 0)
      return -EINVAL;
  }
  else
  {
    mutex_lock(&in->f_pos_lock);
    pos = vf->pos;
    mutex_unlock(&in->f_pos_lock);
  }
  ret = file_copy(vf, pos, out, NULL, 0, count);
  if (ret > 0 && offset)
    *offset = pos + ret;
  else if (ret > 0)
  {
    mutex_lock(&in->f_pos_lock);
    vf->pos = pos + ret;
    mutex_unlock(&in->f_pos_lock);
  }
  return copy_account(ret);
}

int64_t sys_sendfile(int out_fd, int in_fd, off_t *offset, size_t count)
{
  off_t pos;
  int64_t ret;

  if (!offset)
    return do_sendfile(out_fd, in_fd, NULL, count);
  if (copy_from_user(&pos, offset, sizeof(pos)) != 0)
    return -EFAULT;
  ret = do_sendfile(out_fd, in_fd, &pos, count);
  if (ret > 0 && copy_to_user(offset, &pos, sizeof(pos)) != 0)
    return -EFAULT;
  return ret;
}

/* *@uoff, or the position of @f: where a copy_file_range(2) end starts. */
static int copy_range_pos(struct file *f, struct vfs_file *vf,
                          const off_t *uoff, off_t *pos)
{
  if (!uoff)
  {
    mutex_lock(&f->f_pos_lock);
    *pos = vf->pos;
    mutex_unlock(&f->f_pos_lock);
    return 0;
  }
  if (copy_from_user(pos, uoff, sizeof(*pos)) != 0)
    return -EFAULT;
  return *pos < 0 ? -EINVAL : 0;
}

/* After @done bytes: *@uoff or the position of @f moves past them. */
static int copy_range_advance(struct file *f, struct vfs_file *vf,
                              off_t *uoff, off_t pos, int64_t done)
{
  pos += done;
  if (uoff)
    return copy_to_user(uoff, &pos, sizeof(pos)) != 0 ? -EFAULT : 0;
  mutex_lock(&f->f_pos_lock);
  vf->pos = pos;
  mutex_unlock(&f->f_pos_lock);
  return 0;
}

/* Linux generic_copy_file_checks(): two regular files, no overlap. */
static int copy_range_check(struct vfs_file *in, off_t pin,
                            struct vfs_file *out, off_t pout, size_t len)
{
  stat_t si;
  stat_t so;

  if (vfs_fstat(in, &si) != 0 || vfs_fstat(out, &so) != 0)
    return -EINVAL;
  if (S_ISDIR(si.st_mode) || S_ISDIR(so.st_mode))
    return -EISDIR;
  if (!S_ISREG(si.st_mode) || !S_ISREG(so.st_mode))
    return -EINVAL;
  if (si.st_dev == so.st_dev && si.st_ino == so.st_ino &&
      pout < pin + (off_t)len && pin < pout + (off_t)len)
    return -EINVAL;
  return 0;
}

int64_t sys_copy_file_range(int fd_in, off_t *off_in, int fd_out,
                            off_t *off_out, size_t len, unsigned int flags)
{
  struct fd fin __free(fdput) = fdget_read(fd_in);
  struct file *in = fd_file(fin);
  struct fd fout __free(fdput) = fdget_write(fd_out);
  struct file *out = fd_file(fout);
  struct vfs_file *vin;
  struct vfs_file *vout;
  off_t pin;
  off_t pout;
  int64_t ret;
  int rc;

  if (flags != 0)
    return -EINVAL;
  if (!in || !out || (out->flags & O_APPEND))
    return -EBADF;
  vin = file_vfs(in);
  vout = file_vfs(out);
  if (!vin || !vout)
    return -EINVAL;
  rc = copy_range_pos(in, vin, off_in, &pin);
  if (rc == 0)
    rc = copy_range_pos(out, vout, off_out, &pout);
  if (rc == 0)
    rc = copy_range_check(vin, pin, vout, pout, len);
  if (rc != 0)
    return rc;
  ret = file_copy(vin, pin, out, vout, pout, len);
  if (ret > 0)
  {
    rc = copy_range_advance(in, vin, off_in, pin, ret);
    if (rc == 0)
      rc = copy_range_advance(out, vout, off_out, pout, ret);
    if (rc != 0)
      return rc;
  }
  return copy_account(ret);
}

