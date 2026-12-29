/* SPDX-License-Identifier: GPL-3.0-only */
/**
 * IR0 Kernel — Core system software
 * Copyright (C) 2026  Iván Rodriguez
 *
 * This file is part of the IR0 Operating System.
 * Distributed under the terms of the GNU General Public License v3.0.
 * See the LICENSE file in the project root for full license information.
 *
 * File: sys_ia32.c
 * Description: Structures that only i386 has (Linux
 *              arch/x86/kernel/sys_ia32.c).
 */

#include <ir0/compat.h>
#include <ir0/copy_user.h>
#include <ir0/errno.h>
#include <string.h>

/* struct stat64 of <asm/stat.h>, where a 64-bit field is aligned to 4. */
struct ia32_stat64
{
	uint64_t st_dev;
	uint32_t pad0;
	uint32_t st_ino32;
	uint32_t st_mode;
	uint32_t st_nlink;
	uint32_t st_uid;
	uint32_t st_gid;
	uint64_t st_rdev;
	uint32_t pad3;
	int64_t st_size;
	uint32_t st_blksize;
	uint64_t st_blocks;
	uint32_t st_atime_sec;
	uint32_t st_atime_nsec;
	uint32_t st_mtime_sec;
	uint32_t st_mtime_nsec;
	uint32_t st_ctime_sec;
	uint32_t st_ctime_nsec;
	uint64_t st_ino;
} __attribute__((packed));

_Static_assert(sizeof(struct ia32_stat64) == 96, "i386 struct stat64");

int cp_stat64(void *ubuf, const stat_t *stat)
{
	struct ia32_stat64 st;

	memset(&st, 0, sizeof(st));
	st.st_dev = (uint64_t)stat->st_dev;
	st.st_ino32 = (uint32_t)stat->st_ino;
	st.st_mode = (uint32_t)stat->st_mode;
	st.st_nlink = (uint32_t)stat->st_nlink;
	st.st_uid = (uint32_t)stat->st_uid;
	st.st_gid = (uint32_t)stat->st_gid;
	st.st_rdev = (uint64_t)stat->st_rdev;
	st.st_size = (int64_t)stat->st_size;
	st.st_blksize = (uint32_t)stat->st_blksize;
	st.st_blocks = (uint64_t)stat->st_blocks;
	st.st_atime_sec = (uint32_t)stat->st_atime;
	st.st_mtime_sec = (uint32_t)stat->st_mtime;
	st.st_ctime_sec = (uint32_t)stat->st_ctime;
	st.st_ino = (uint64_t)stat->st_ino;
	return copy_to_user(ubuf, &st, sizeof(st)) != 0 ? -EFAULT : 0;
}
