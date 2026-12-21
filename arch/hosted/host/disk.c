/* SPDX-License-Identifier: GPL-3.0-only */
/**
 * IR0 Kernel - Hosted: disks
 *
 * Copyright (C) 2026 Iván Rodriguez
 *
 * File: disk.c
 * Description: A disk of the machine is a file of the host.
 */

#define _GNU_SOURCE

#include "../host.h"
#include "internal.h"

#include <errno.h>
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

#define DISKS_MAX 8

static struct
{
	int fd;
	uint64_t size;
} disks[DISKS_MAX];
static unsigned int disk_count;

int host_disk_add(const char *path)
{
	struct stat st;
	int fd;

	if (disk_count == DISKS_MAX)
		return -ENOSPC;
	fd = open(path, O_RDWR | O_CLOEXEC);
	if (fd < 0)
		return -errno;
	if (fstat(fd, &st) != 0 || !S_ISREG(st.st_mode))
	{
		close(fd);
		return -EINVAL;
	}
	disks[disk_count].fd = fd;
	disks[disk_count].size = (uint64_t)st.st_size;
	disk_count++;
	return 0;
}

uint64_t host_disk_size(unsigned int disk)
{
	return disk < disk_count ? disks[disk].size : 0;
}

/* The disk was checked by whoever registered it; a short transfer is EIO. */
int host_disk_read(unsigned int disk, uint64_t offset, void *buf, size_t len)
{
	char *p = buf;

	while (len > 0)
	{
		ssize_t n = pread(disks[disk].fd, p, len, (off_t)offset);

		if (n < 0 && errno == EINTR)
			continue;
		if (n <= 0)
			return -EIO;
		p += n;
		offset += (uint64_t)n;
		len -= (size_t)n;
	}
	return 0;
}

int host_disk_write(unsigned int disk, uint64_t offset, const void *buf,
		    size_t len)
{
	const char *p = buf;

	while (len > 0)
	{
		ssize_t n = pwrite(disks[disk].fd, p, len, (off_t)offset);

		if (n < 0 && errno == EINTR)
			continue;
		if (n <= 0)
			return -EIO;
		p += n;
		offset += (uint64_t)n;
		len -= (size_t)n;
	}
	return 0;
}

int host_disk_flush(unsigned int disk)
{
	return fdatasync(disks[disk].fd) == 0 ? 0 : -EIO;
}
