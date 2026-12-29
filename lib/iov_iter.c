/**
 * IR0 Kernel — Core system software
 * Copyright (C) 2026  Iván Rodriguez
 *
 * This file is part of the IR0 Operating System.
 * Distributed under the terms of the GNU General Public License v3.0.
 * See the LICENSE file in the project root for full license information.
 *
 * File: iov_iter.c
 * Description: Iteration over the user buffers of a scatter/gather call
 */

/* SPDX-License-Identifier: GPL-3.0-only */
#include <ir0/compat.h>
#include <ir0/copy_user.h>
#include <ir0/errno.h>
#include <ir0/kmem.h>
#include <ir0/types.h>
#include <ir0/uio.h>
#include <string.h>

void iov_iter_init_one(struct iov_iter *i, struct iovec *iov, void *ubuf,
		       size_t len)
{
	iov->iov_base = ubuf;
	iov->iov_len = len;
	i->iov = iov;
	i->nr_segs = 1;
	i->iov_offset = 0;
	i->count = len;
	i->kernel = 0;
}

void iov_iter_kvec(struct iov_iter *i, struct iovec *iov, void *kbuf,
		   size_t len)
{
	iov_iter_init_one(i, iov, kbuf, len);
	i->kernel = 1;
}

/* The array itself, in the layout of the caller's ABI. */
static int iovec_from_user(struct iovec *iov, const struct iovec *uvec,
			   size_t nr_segs)
{
	const struct compat_iovec *cvec = (const struct compat_iovec *)uvec;
	struct compat_iovec v;
	size_t seg;

	if (!in_compat_syscall())
		return nr_segs && copy_from_user(iov, uvec,
						 nr_segs * sizeof(*iov)) != 0 ?
			       -EFAULT : 0;
	for (seg = 0; seg < nr_segs; seg++)
	{
		if (copy_from_user(&v, &cvec[seg], sizeof(v)) != 0)
			return -EFAULT;
		/* Negative as the ssize_t of 32 bits. */
		if ((int32_t)v.iov_len < 0)
			return -EINVAL;
		iov[seg].iov_base = compat_ptr(v.iov_base);
		iov[seg].iov_len = v.iov_len;
	}
	return 0;
}

int import_iovec(const struct iovec *uvec, size_t nr_segs,
		 struct iovec **iovp, struct iov_iter *i)
{
	struct iovec *iov = *iovp;
	struct iovec *heap = NULL;
	size_t total = 0;
	size_t seg;
	int err;

	*iovp = NULL;
	if (nr_segs > IR0_UIO_MAXIOV)
		return -EINVAL;
	if (nr_segs > UIO_FASTIOV)
	{
		heap = kmalloc(nr_segs * sizeof(*iov));
		if (!heap)
			return -ENOMEM;
		iov = heap;
	}
	err = iovec_from_user(iov, uvec, nr_segs);
	for (seg = 0; seg < nr_segs && !err; seg++)
	{
		if ((ssize_t)iov[seg].iov_len < 0)
			err = -EINVAL;
		else if (iov[seg].iov_len &&
			 !access_ok(iov[seg].iov_base, iov[seg].iov_len))
			err = -EFAULT;
		else if (iov[seg].iov_len > MAX_RW_COUNT - total)
			iov[seg].iov_len = MAX_RW_COUNT - total;
		total += iov[seg].iov_len;
	}
	if (err)
	{
		kfree(heap);
		return err;
	}
	i->iov = iov;
	i->nr_segs = nr_segs;
	i->iov_offset = 0;
	i->count = total;
	i->kernel = 0;
	*iovp = heap;
	return 0;
}

/* The rest of the current buffer, up to @len bytes; 0 at the end. */
static size_t iov_iter_span(struct iov_iter *i, size_t len, char **ubuf)
{
	size_t n;

	while (i->nr_segs && i->iov_offset == i->iov->iov_len)
	{
		i->iov++;
		i->nr_segs--;
		i->iov_offset = 0;
	}
	if (!i->nr_segs)
		return 0;
	*ubuf = (char *)i->iov->iov_base + i->iov_offset;
	n = i->iov->iov_len - i->iov_offset;
	return n < len ? n : len;
}

void iov_iter_advance(struct iov_iter *i, size_t len)
{
	size_t n;
	char *ubuf;

	while (len && (n = iov_iter_span(i, len, &ubuf)) != 0)
	{
		i->iov_offset += n;
		i->count -= n;
		len -= n;
	}
}

size_t copy_from_iter(void *dst, size_t len, struct iov_iter *i)
{
	size_t done = 0;
	char *ubuf;
	size_t n;

	while (done < len && (n = iov_iter_span(i, len - done, &ubuf)) != 0)
	{
		if (i->kernel)
			memcpy((char *)dst + done, ubuf, n);
		else if (copy_from_user((char *)dst + done, ubuf, n) != 0)
			break;
		iov_iter_advance(i, n);
		done += n;
	}
	return done;
}

size_t copy_to_iter(const void *src, size_t len, struct iov_iter *i)
{
	size_t done = 0;
	char *ubuf;
	size_t n;

	while (done < len && (n = iov_iter_span(i, len - done, &ubuf)) != 0)
	{
		if (i->kernel)
			memcpy(ubuf, (const char *)src + done, n);
		else if (copy_to_user(ubuf, (const char *)src + done, n) != 0)
			break;
		iov_iter_advance(i, n);
		done += n;
	}
	return done;
}
