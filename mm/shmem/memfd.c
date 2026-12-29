/* SPDX-License-Identifier: GPL-3.0-only */
/**
 * IR0 Kernel — Core system software
 * Copyright (C) 2026  Iván Rodriguez
 *
 * File: memfd.c
 * Description: memfd_create(2).
 */

#include <ir0/copy_user.h>
#include <ir0/err.h>
#include <ir0/errno.h>
#include <ir0/fcntl.h>
#include <ir0/file.h>
#include <ir0/memfd.h>
#include <ir0/shmem.h>
#include <string.h>

/* Linux MFD_NAME_PREFIX "/memfd:", MFD_NAME_MAX_LEN and " (deleted)". */
#define MEMFD_NAME_MAX 249
#define MEMFD_FLAGS (IR0_MFD_CLOEXEC | IR0_MFD_ALLOW_SEALING | \
		     IR0_MFD_NOEXEC_SEAL | IR0_MFD_EXEC)
/* F_SEAL_EXEC: what MFD_NOEXEC_SEAL starts with. */
#define MEMFD_SEAL_EXEC 0x20u

int64_t sys_memfd_create(const char *uname, unsigned int flags)
{
	static const char prefix[] = "/memfd:";
	static const char suffix[] = " (deleted)";
	const size_t at = sizeof(prefix) - 1;
	char name[sizeof(prefix) + MEMFD_NAME_MAX + sizeof(suffix)];
	struct file *f;
	long len;
	int fd;

	if ((flags & ~MEMFD_FLAGS) ||
	    (flags & (IR0_MFD_EXEC | IR0_MFD_NOEXEC_SEAL)) ==
		    (IR0_MFD_EXEC | IR0_MFD_NOEXEC_SEAL))
		return -EINVAL;
	memcpy(name, prefix, at);
	len = strncpy_from_user(name + at, uname, MEMFD_NAME_MAX + 1);
	if (len < 0)
		return len;
	if (len > MEMFD_NAME_MAX)
		return -EINVAL;
	memcpy(name + at + len, suffix, sizeof(suffix));
	f = shmem_file_setup(name, 0, 0);
	if (IS_ERR(f))
		return PTR_ERR(f);
	/*
	 * Linux memfd_create(): sealable with MFD_ALLOW_SEALING, and
	 * MFD_NOEXEC_SEAL is that and F_SEAL_EXEC.
	 */
	if (flags & IR0_MFD_NOEXEC_SEAL)
		(void)shmem_init_seals(f, MEMFD_SEAL_EXEC);
	else if (flags & IR0_MFD_ALLOW_SEALING)
		(void)shmem_init_seals(f, 0);
	fd = fd_install_file(f, (flags & IR0_MFD_CLOEXEC) ? O_CLOEXEC : 0);
	if (fd < 0)
		fput(f);
	return fd;
}
