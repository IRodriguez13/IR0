/* SPDX-License-Identifier: GPL-3.0-only */
/**
 * IR0 Kernel — Core system software
 * Copyright (C) 2026  Iván Rodriguez
 *
 * This file is part of the IR0 Operating System.
 * Distributed under the terms of the GNU General Public License v3.0.
 * See the LICENSE file in the project root for full license information.
 *
 * File: compat.c
 * Description: File system calls of a 32-bit ABI whose structures or offsets
 *              differ (Linux fs/statfs.c, fcntl.c, read_write.c).
 */

#include <ir0/fs_compat.h>
#include <ir0/compat.h>
#include <ir0/copy_user.h>
#include <ir0/errno.h>
#include <ir0/fcntl.h>
#include <ir0/statfs.h>
#include <fs/fs_path_syscalls.h>
#include <fs/fs_syscalls.h>
#include <string.h>

/* The last offset a struct flock of 32 bits tells. */
#define COMPAT_OFF_T_MAX 0x7fffffffL

struct compat_statfs
{
	int32_t f_type;
	int32_t f_bsize;
	uint32_t f_blocks;
	uint32_t f_bfree;
	uint32_t f_bavail;
	uint32_t f_files;
	uint32_t f_ffree;
	int32_t f_fsid[2];
	int32_t f_namelen;
	int32_t f_frsize;
	int32_t f_flags;
	int32_t f_spare[4];
};

/* i386 aligns 8 bytes to 4: 84 bytes, not 88. */
struct compat_statfs64
{
	uint32_t f_type;
	uint32_t f_bsize;
	uint64_t f_blocks;
	uint64_t f_bfree;
	uint64_t f_bavail;
	uint64_t f_files;
	uint64_t f_ffree;
	int32_t f_fsid[2];
	uint32_t f_namelen;
	uint32_t f_frsize;
	uint32_t f_flags;
	uint32_t f_spare[4];
} __attribute__((packed, aligned(4)));

struct compat_flock
{
	int16_t l_type;
	int16_t l_whence;
	int32_t l_start;
	int32_t l_len;
	int32_t l_pid;
};

struct compat_flock64
{
	int16_t l_type;
	int16_t l_whence;
	int64_t l_start;
	int64_t l_len;
	int32_t l_pid;
} __attribute__((packed, aligned(4)));

/* 1 for a count that 32 bits do not hold; -1, unknown, is that in both. */
static int count_overflows(unsigned long count)
{
	return count != (unsigned long)-1 && count > UINT32_MAX;
}

static int put_compat_statfs(const struct ir0_statfs *st, void *buf)
{
	struct compat_statfs out;

	if ((st->f_blocks | st->f_bfree | st->f_bavail |
	     (unsigned long)st->f_bsize | (unsigned long)st->f_frsize) >
	    UINT32_MAX ||
	    count_overflows(st->f_files) || count_overflows(st->f_ffree))
		return -EOVERFLOW;
	memset(&out, 0, sizeof(out));
	out.f_type = (int32_t)st->f_type;
	out.f_bsize = (int32_t)st->f_bsize;
	out.f_blocks = (uint32_t)st->f_blocks;
	out.f_bfree = (uint32_t)st->f_bfree;
	out.f_bavail = (uint32_t)st->f_bavail;
	out.f_files = (uint32_t)st->f_files;
	out.f_ffree = (uint32_t)st->f_ffree;
	out.f_fsid[0] = st->f_fsid.val[0];
	out.f_fsid[1] = st->f_fsid.val[1];
	out.f_namelen = (int32_t)st->f_namelen;
	out.f_frsize = (int32_t)st->f_frsize;
	out.f_flags = (int32_t)st->f_flags;
	return copy_to_user(buf, &out, sizeof(out)) != 0 ? -EFAULT : 0;
}

static int put_compat_statfs64(const struct ir0_statfs *st, void *buf)
{
	struct compat_statfs64 out;

	memset(&out, 0, sizeof(out));
	out.f_type = (uint32_t)st->f_type;
	out.f_bsize = (uint32_t)st->f_bsize;
	out.f_blocks = st->f_blocks;
	out.f_bfree = st->f_bfree;
	out.f_bavail = st->f_bavail;
	out.f_files = st->f_files;
	out.f_ffree = st->f_ffree;
	out.f_fsid[0] = st->f_fsid.val[0];
	out.f_fsid[1] = st->f_fsid.val[1];
	out.f_namelen = (uint32_t)st->f_namelen;
	out.f_frsize = (uint32_t)st->f_frsize;
	out.f_flags = (uint32_t)st->f_flags;
	return copy_to_user(buf, &out, sizeof(out)) != 0 ? -EFAULT : 0;
}

int64_t compat_sys_statfs(const char *pathname, void *buf)
{
	struct ir0_statfs st;
	int64_t ret = user_statfs(pathname, &st);

	return ret ? ret : put_compat_statfs(&st, buf);
}

int64_t compat_sys_fstatfs(int fd, void *buf)
{
	struct ir0_statfs st;
	int64_t ret = fd_statfs(fd, &st);

	return ret ? ret : put_compat_statfs(&st, buf);
}

int64_t compat_sys_statfs64(const char *pathname, size_t size, void *buf)
{
	struct ir0_statfs st;
	int64_t ret;

	if (size != sizeof(struct compat_statfs64))
		return -EINVAL;
	ret = user_statfs(pathname, &st);
	return ret ? ret : put_compat_statfs64(&st, buf);
}

int64_t compat_sys_fstatfs64(int fd, size_t size, void *buf)
{
	struct ir0_statfs st;
	int64_t ret;

	if (size != sizeof(struct compat_statfs64))
		return -EINVAL;
	ret = fd_statfs(fd, &st);
	return ret ? ret : put_compat_statfs64(&st, buf);
}

int64_t compat_sys_sendfile(int out_fd, int in_fd, void *offset, size_t count)
{
	int32_t pos32;
	off_t pos;
	int64_t ret;

	if (!offset)
		return do_sendfile(out_fd, in_fd, NULL, count);
	if (copy_from_user(&pos32, offset, sizeof(pos32)) != 0)
		return -EFAULT;
	pos = pos32;
	if (pos == COMPAT_OFF_T_MAX)
		return -EOVERFLOW;
	if (pos >= 0 && count > (size_t)(COMPAT_OFF_T_MAX - pos))
		count = (size_t)(COMPAT_OFF_T_MAX - pos);
	ret = do_sendfile(out_fd, in_fd, &pos, count);
	pos32 = (int32_t)pos;
	if (ret > 0 && copy_to_user(offset, &pos32, sizeof(pos32)) != 0)
		return -EFAULT;
	return ret;
}

static int cmd_has_flock32(int cmd)
{
	return cmd == F_GETLK || cmd == F_SETLK || cmd == F_SETLKW;
}

int get_flock(struct linux_flock *l, const void *uarg, int cmd)
{
	struct compat_flock l32;
	struct compat_flock64 l64;

	if (!in_compat_syscall())
		return copy_from_user(l, uarg, sizeof(*l)) != 0 ? -EFAULT : 0;
	memset(l, 0, sizeof(*l));
	if (cmd_has_flock32(cmd))
	{
		if (copy_from_user(&l32, uarg, sizeof(l32)) != 0)
			return -EFAULT;
		l->l_type = l32.l_type;
		l->l_whence = l32.l_whence;
		l->l_start = l32.l_start;
		l->l_len = l32.l_len;
		l->l_pid = l32.l_pid;
		return 0;
	}
	if (copy_from_user(&l64, uarg, sizeof(l64)) != 0)
		return -EFAULT;
	l->l_type = l64.l_type;
	l->l_whence = l64.l_whence;
	l->l_start = l64.l_start;
	l->l_len = l64.l_len;
	l->l_pid = l64.l_pid;
	return 0;
}

int put_flock(const struct linux_flock *l, void *uarg, int cmd)
{
	struct compat_flock l32 = {
		.l_type = l->l_type,
		.l_whence = l->l_whence,
		.l_start = (int32_t)l->l_start,
		.l_len = (int32_t)(l->l_len > COMPAT_OFF_T_MAX ?
				   COMPAT_OFF_T_MAX : l->l_len),
		.l_pid = l->l_pid,
	};
	struct compat_flock64 l64 = {
		.l_type = l->l_type,
		.l_whence = l->l_whence,
		.l_start = l->l_start,
		.l_len = l->l_len,
		.l_pid = l->l_pid,
	};

	if (!in_compat_syscall())
		return copy_to_user(uarg, l, sizeof(*l)) != 0 ? -EFAULT : 0;
	if (!cmd_has_flock32(cmd))
		return copy_to_user(uarg, &l64, sizeof(l64)) != 0 ? -EFAULT : 0;
	/* Linux fixup_compat_flock(): a length is cut, a start cannot be. */
	if (l->l_start > COMPAT_OFF_T_MAX)
		return -EOVERFLOW;
	return copy_to_user(uarg, &l32, sizeof(l32)) != 0 ? -EFAULT : 0;
}
