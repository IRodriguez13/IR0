// SPDX-License-Identifier: GPL-3.0-only
/**
 * IR0 Kernel — Core system software
 * Copyright (C) 2025–2026  Iván Rodriguez
 *
 * File: copy_user.c
 * Description: access_ok() and copy_{to,from}_user() for the current process.
 *              User processes are checked against the ISA user VA window and
 *              copied by the CPU at their own addresses, through their page
 *              tables where it finds no page or no permission (COW-safe,
 *              -EFAULT). Kernel threads pass kernel buffers.
 */

#include <ir0/atomic.h>
#include <ir0/copy_user.h>
#include "process.h"
#include <ir0/paging.h>
#include <ir0/uaccess.h>
#include <string.h>
#include "user_va.h"

/* What strncpy_from_user() reads at a time: a power of two below a page. */
#define STRNCPY_CHUNK 64

/*
 * Kernel threads (KERNEL_MODE: dbgshell, ktest harness) call syscalls with
 * kernel buffers, so every user-pointer check passes their pointers through,
 * like Linux uaccess_kernel(). The mode is fixed at spawn, inherited by
 * fork, and exec requires USER_MODE, so no pointer from userspace is ever
 * checked under this rule.
 */
static int uaccess_kernel(const process_t *current)
{
	return current && current->mode == KERNEL_MODE;
}

int access_ok(const void *addr, size_t size)
{
	if (uaccess_kernel(process_get_current()))
		return 1;
	return mm_user_va_ok((uintptr_t)addr, size);
}

/*
 * The first bytes of @n at user address @addr that lie in one page: what goes
 * through the page tables after the CPU found that page missing or read-only.
 */
static size_t rest_of_page(uintptr_t addr, size_t n)
{
	const size_t room = PAGE_SIZE_4KB - (addr & (PAGE_SIZE_4KB - 1));

	return n < room ? n : room;
}

int copy_to_user(void *dst, const void *src, size_t n)
{
	process_t *current = process_get_current();

	if (n == 0)
		return 0;

	if (uaccess_kernel(current))
	{
		memcpy(dst, src, n);
		return 0;
	}

	if (!current || !process_pgd(current) ||
	    !mm_user_va_ok((uintptr_t)dst, n))
		return -EFAULT;
	/*
	 * The CPU copies at the program's address. Where it cannot, the walk of
	 * the page tables faults that page in, or says that there is none: a
	 * fault in the copy itself never sleeps, so any lock may be held.
	 */
	for (;;)
	{
		const size_t left = raw_copy_to_user(dst, src, n);
		size_t chunk;

		if (left == 0)
			return 0;
		dst = (char *)dst + (n - left);
		src = (const char *)src + (n - left);
		chunk = rest_of_page((uintptr_t)dst, left);
		if (copy_to_user_mm(process_pgd(current), (uintptr_t)dst, src, chunk) != 0)
			return -EFAULT;
		dst = (char *)dst + chunk;
		src = (const char *)src + chunk;
		n = left - chunk;
		if (n == 0)
			return 0;
	}
}

int clear_user(void *dst, size_t n)
{
	process_t *current = process_get_current();

	if (n == 0)
		return 0;
	if (uaccess_kernel(current))
	{
		memset(dst, 0, n);
		return 0;
	}
	if (!current || !process_pgd(current) ||
	    !mm_user_va_ok((uintptr_t)dst, n))
		return -EFAULT;
	for (;;)
	{
		const size_t left = raw_clear_user(dst, n);
		size_t chunk;

		if (left == 0)
			return 0;
		dst = (char *)dst + (n - left);
		chunk = rest_of_page((uintptr_t)dst, left);
		if (clear_user_mm(process_pgd(current), (uintptr_t)dst, chunk) != 0)
			return -EFAULT;
		dst = (char *)dst + chunk;
		n = left - chunk;
		if (n == 0)
			return 0;
	}
}

int copy_from_user(void *dst, const void *src, size_t n)
{
	process_t *current = process_get_current();

	if (n == 0)
		return 0;

	if (uaccess_kernel(current))
	{
		memcpy(dst, src, n);
		return 0;
	}

	if (!current || !process_pgd(current) ||
	    !mm_user_va_ok((uintptr_t)src, n))
		return -EFAULT;
	/* As in copy_to_user(). */
	for (;;)
	{
		const size_t left = raw_copy_from_user(dst, src, n);
		size_t chunk;

		if (left == 0)
			return 0;
		dst = (char *)dst + (n - left);
		src = (const char *)src + (n - left);
		chunk = rest_of_page((uintptr_t)src, left);
		if (copy_from_user_mm(process_pgd(current), (uintptr_t)src, dst, chunk) != 0)
			return -EFAULT;
		dst = (char *)dst + chunk;
		src = (const char *)src + chunk;
		n = left - chunk;
		if (n == 0)
			return 0;
	}
}

int copy_struct_from_user(void *dst, size_t ksize, const void *src, size_t usize)
{
	const unsigned char *tail = (const unsigned char *)src + ksize;
	unsigned char chunk[64];
	size_t size = usize < ksize ? usize : ksize;
	size_t left = usize - size;
	size_t n;
	size_t i;

	for (; left; left -= n, tail += n)
	{
		n = left < sizeof(chunk) ? left : sizeof(chunk);
		if (copy_from_user(chunk, tail, n) != 0)
			return -EFAULT;
		for (i = 0; i < n; i++)
		{
			if (chunk[i])
				return -E2BIG;
		}
	}
	memset((unsigned char *)dst + size, 0, ksize - size);
	return copy_from_user(dst, src, size);
}

int cmpxchg_user(uint32_t *uaddr, uint32_t *old, uint32_t new_value)
{
	process_t *current = process_get_current();

	if (uaccess_kernel(current))
	{
		*old = cmpxchg(uaddr, *old, new_value);
		return 0;
	}
	if (!current || !process_pgd(current))
		return -EFAULT;
	return cmpxchg_user_mm(process_pgd(current), (uintptr_t)uaddr, old,
			       new_value);
}

long strncpy_from_user(char *dst, const char *src, long count)
{
	uintptr_t addr = (uintptr_t)src;
	long done = 0;

	if (count <= 0)
		return 0;
	if (!dst || !src)
		return -EFAULT;

	/* A string of the kernel ends at its NUL: what follows is not ours. */
	if (uaccess_kernel(process_get_current()))
	{
		for (done = 0; done < count; done++)
		{
			dst[done] = src[done];
			if (dst[done] == '\0')
				return done;
		}
		return count;
	}

	/*
	 * Aligned pieces, so a string that ends just before an unmapped page
	 * never touches it; short ones, as paths are.
	 */
	while (done < count)
	{
		size_t chunk = STRNCPY_CHUNK - ((addr + (uintptr_t)done) &
						(STRNCPY_CHUNK - 1));
		size_t i;

		if (chunk > (size_t)(count - done))
			chunk = (size_t)(count - done);
		if (copy_from_user(dst + done, (const void *)(addr + (uintptr_t)done),
				   chunk) != 0)
			return -EFAULT;
		for (i = 0; i < chunk; i++)
		{
			if (dst[done + (long)i] == '\0')
				return done + (long)i;
		}
		done += (long)chunk;
	}

	return count;
}
