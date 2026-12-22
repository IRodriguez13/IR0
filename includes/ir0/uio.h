/* SPDX-License-Identifier: GPL-3.0-only */
/**
 * IR0 Kernel — scatter/gather I/O types (Linux uapi subset).
 */

#ifndef _IR0_UIO_H
#define _IR0_UIO_H

#include <stddef.h>

struct iovec
{
	void *iov_base;
	size_t iov_len;
};

#define IR0_UIO_MAXIOV 1024

/* The most one read or write moves (Linux MAX_RW_COUNT). */
#define MAX_RW_COUNT 0x7ffff000UL

/* As many iovecs fit on the stack of a call; more are allocated. */
#define UIO_FASTIOV 8

/*
 * Linux struct iov_iter: what is left of an array of user buffers, or of
 * kernel ones (ITER_KVEC) when the kernel moves data between files.
 */
struct iov_iter
{
	const struct iovec *iov; /* kernel copy of the array */
	size_t nr_segs;
	size_t iov_offset; /* done of iov[0] */
	size_t count;      /* bytes left in all of them */
	int kernel;        /* the buffers are kernel memory */
};

/* One buffer, described by the caller's *@iov. */
void iov_iter_init_one(struct iov_iter *i, struct iovec *iov, void *ubuf,
		       size_t len);
/* One kernel buffer (Linux iov_iter_kvec()). */
void iov_iter_kvec(struct iov_iter *i, struct iovec *iov, void *kbuf,
		   size_t len);
/*
 * Copy in the array @uvec of @nr_segs and check it: EINVAL for a length that
 * is negative as ssize_t, EFAULT for a buffer outside user space. What goes
 * past MAX_RW_COUNT is left out. *@iovp
 * names an array of UIO_FASTIOV, used when it is enough; on return it is
 * NULL, or an allocated array to kfree().
 */
int import_iovec(const struct iovec *uvec, size_t nr_segs,
		 struct iovec **iovp, struct iov_iter *i);

static inline size_t iov_iter_count(const struct iov_iter *i)
{
	return i->count;
}

/* Skip @len bytes. */
void iov_iter_advance(struct iov_iter *i, size_t len);
/* Copy up to @len bytes and advance. Short of it only at a fault. */
size_t copy_from_iter(void *dst, size_t len, struct iov_iter *i);
size_t copy_to_iter(const void *src, size_t len, struct iov_iter *i);

#endif /* _IR0_UIO_H */
