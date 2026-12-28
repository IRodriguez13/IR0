// SPDX-License-Identifier: GPL-3.0-only
/**
 * IR0 Kernel — Core system software
 * Copyright (C) 2025–2026  Iván Rodriguez
 *
 * File: copy_user.c
 * Description: access_ok() and copy_{to,from}_user() for the current process.
 *              User processes are checked against the ISA user VA window and
 *              copied through their page tables (COW-safe, -EFAULT instead
 *              of a kernel fault). Kernel threads pass kernel buffers.
 */

#include <ir0/atomic.h>
#include <ir0/copy_user.h>
#include "process.h"
#include <ir0/paging.h>
#include <string.h>
#include "user_va.h"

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

	/*
	 * Walk the process page tables instead of dereferencing @dst: safe under
	 * any active root, and guard/unmapped/supervisor pages give -EFAULT
	 * instead of a kernel page fault.
	 */
	if (!current || !process_pgd(current))
		return -EFAULT;
	return copy_to_user_mm(process_pgd(current), (uintptr_t)dst, src, n);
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
	if (!current || !process_pgd(current))
		return -EFAULT;
	return clear_user_mm(process_pgd(current), (uintptr_t)dst, n);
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

	if (!current || !process_pgd(current))
		return -EFAULT;
	return copy_from_user_mm(process_pgd(current), (uintptr_t)src, dst, n);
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
	 * Copy at most to the end of each source page, so a string that ends
	 * just before an unmapped page never touches it.
	 */
	while (done < count)
	{
		size_t chunk = PAGE_SIZE_4KB - ((addr + (uintptr_t)done) &
						(PAGE_SIZE_4KB - 1));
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
