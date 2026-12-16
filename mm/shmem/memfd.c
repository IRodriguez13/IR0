/* SPDX-License-Identifier: GPL-3.0-only */
/**
 * IR0 Kernel — Core system software
 * Copyright (C) 2026  Iván Rodriguez
 *
 * File: memfd.c
 * Description: memfd_create(2).
 */

#include <ir0/copy_user.h>
#include <ir0/errno.h>
#include <ir0/fcntl.h>
#include <ir0/file.h>
#include <ir0/memfd.h>
#include <ir0/shmem.h>
#include <string.h>

/* Linux MFD_NAME_PREFIX "/memfd:", MFD_NAME_MAX_LEN and " (deleted)". */
#define MEMFD_NAME_MAX 249

int64_t sys_memfd_create(const char *uname, unsigned int flags)
{
	static const char prefix[] = "/memfd:";
	static const char suffix[] = " (deleted)";
	const size_t at = sizeof(prefix) - 1;
	char name[sizeof(prefix) + MEMFD_NAME_MAX + sizeof(suffix)];
	struct file *f;
	long len;
	int fd;

	if (flags & ~IR0_MFD_CLOEXEC)
		return -EINVAL;
	memcpy(name, prefix, at);
	len = strncpy_from_user(name + at, uname, MEMFD_NAME_MAX + 1);
	if (len < 0)
		return len;
	if (len > MEMFD_NAME_MAX)
		return -EINVAL;
	memcpy(name + at + len, suffix, sizeof(suffix));
	f = shmem_file_setup(name, 0, 0);
	if (!f)
		return -ENOMEM;
	fd = fd_install_file(f, (flags & IR0_MFD_CLOEXEC) ? O_CLOEXEC : 0);
	if (fd < 0)
		fput(f);
	return fd;
}
