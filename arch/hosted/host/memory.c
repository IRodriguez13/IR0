/* SPDX-License-Identifier: GPL-3.0-only */
/**
 * IR0 Kernel - Hosted: memory from the host
 *
 * Copyright (C) 2026 Iván Rodriguez
 *
 * File: memory.c
 * Description: RAM is a file without a name, so that the processes of the
 *              guests can map the same pages; the rest is private.
 */

#define _GNU_SOURCE

#include "../host.h"
#include "internal.h"

#include <errno.h>
#include <sys/mman.h>
#include <unistd.h>

static int ram_fd = -1;

static int map_at(uintptr_t va, size_t size, int flags, int fd)
{
	void *p = mmap((void *)va, size, PROT_READ | PROT_WRITE,
		       flags | MAP_FIXED_NOREPLACE, fd, 0);

	if (p == MAP_FAILED)
		return -errno;
	/* A host older than the flag takes the address as a hint. */
	if (p != (void *)va)
	{
		munmap(p, size);
		return -EEXIST;
	}
	return 0;
}

int host_ram_map(uintptr_t va, size_t size)
{
	int ret;

	ram_fd = memfd_create("ir0-ram", MFD_CLOEXEC);
	if (ram_fd < 0)
		return -errno;
	if (ftruncate(ram_fd, (off_t)size) != 0)
		ret = -errno;
	else
		ret = map_at(va, size, MAP_SHARED, ram_fd);
	if (ret != 0)
	{
		close(ram_fd);
		ram_fd = -1;
	}
	return ret;
}

int host_ram_fd(void)
{
	return ram_fd;
}

int host_memory_map(uintptr_t va, size_t size)
{
	return map_at(va, size, MAP_PRIVATE | MAP_ANONYMOUS, -1);
}

void host_memory_unmap(uintptr_t va, size_t size)
{
	munmap((void *)va, size);
}
