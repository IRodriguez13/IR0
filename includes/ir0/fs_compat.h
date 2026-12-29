/* SPDX-License-Identifier: GPL-3.0-only */
/* The structures of statfs(2) and of fcntl(2) locks of a 32-bit ABI. */

#pragma once

#include <ir0/file_lock.h>
#include <stddef.h>
#include <stdint.h>

/* statfs(2) and fstatfs(2): EOVERFLOW for a number past 32 bits. */
int64_t compat_sys_statfs(const char *pathname, void *buf);
int64_t compat_sys_fstatfs(int fd, void *buf);
/* statfs64(2) and fstatfs64(2); @size is that of the structure at @buf. */
int64_t compat_sys_statfs64(const char *pathname, size_t size, void *buf);
int64_t compat_sys_fstatfs64(int fd, size_t size, void *buf);

/* sendfile(2) with an offset of 32 bits: EOVERFLOW from 2 GiB on. */
int64_t compat_sys_sendfile(int out_fd, int in_fd, void *offset, size_t count);

/*
 * The lock at @uarg of the command @cmd of fcntl(2) in either ABI. The 32-bit
 * one has a struct flock with offsets of 32 bits, and a struct flock64 for
 * F_GETLK64 and its pairs and for the OFD commands.
 */
int get_flock(struct linux_flock *l, const void *uarg, int cmd);
int put_flock(const struct linux_flock *l, void *uarg, int cmd);
