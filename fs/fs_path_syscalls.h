/**
 * IR0 Kernel — Core system software
 * Copyright (C) 2026  Iván Rodriguez
 *
 * This file is part of the IR0 Operating System.
 * Distributed under the terms of the GNU General Public License v3.0.
 * See the LICENSE file in the project root for full license information.
 *
 * File: fs_path_syscalls.h
 * Description: path-based filesystem syscalls (split from syscalls.c)
 */

/* SPDX-License-Identifier: GPL-3.0-only */

#pragma once

#include <stddef.h>
#include <ir0/types.h>
#include <ir0/time.h>

struct ir0_statfs;

int64_t sys_mount(const char *dev, const char *mountpoint, const char *fstype,
		  unsigned long flags, const void *data);
int64_t sys_umount(const char *target, int flags);
int64_t sys_sync(void);
int64_t sys_fsync(int fd);
int64_t sys_syncfs(int fd);
int64_t sys_fdatasync(int fd);
int64_t sys_mkdir(const char *pathname, mode_t mode);
int64_t sys_mkdirat(int dirfd, const char *pathname, mode_t mode);
int64_t sys_chmod(const char *path, mode_t mode);
int64_t sys_chown(const char *path, uid_t owner, gid_t group);
int64_t sys_lchown(const char *path, uid_t owner, gid_t group);
int64_t sys_link(const char *oldpath, const char *newpath);
int64_t sys_linkat(int olddirfd, const char *oldpath, int newdirfd,
                   const char *newpath, int flags);
int64_t sys_rename(const char *oldpath, const char *newpath);
int64_t sys_access(const char *pathname, int mode);
int64_t sys_faccessat(int dirfd, const char *pathname, int mode);
int64_t sys_faccessat2(int dirfd, const char *pathname, int mode, int flags);
int64_t sys_chdir(const char *pathname);
/*
 * Kernel-path chdir (no userspace pointer check). Used by sys_fchdir and
 * after sys_chdir has validated/copied the user string.
 */
int64_t ir0_chdir_resolved(const char *pathname);
int64_t sys_getcwd(char *buf, size_t size);
int64_t sys_chroot(const char *path);
int64_t sys_pivot_root(const char *new_root, const char *put_old);
int64_t sys_utimensat(int dirfd, const char *pathname,
                      const struct timespec *times, int flags);
int64_t sys_unlink(const char *pathname);
int64_t sys_truncate(const char *pathname, off_t length);
int64_t sys_ftruncate(int fd, off_t length);
int64_t sys_fallocate(int fd, int mode, off_t offset, off_t len);
int64_t sys_fadvise64(int fd, off_t offset, off_t len, int advice);
int64_t sys_readahead(int fd, off_t offset, size_t count);
int64_t sys_rmdir(const char *pathname);
/* What statfs(2) and fstatfs(2) say of a path of the program, or of @fd. */
int64_t user_statfs(const char *pathname, struct ir0_statfs *st);
int64_t fd_statfs(int fd, struct ir0_statfs *st);
int64_t sys_statfs(const char *pathname, void *buf);
int64_t sys_fstatfs(int fd, void *buf);
int64_t sys_setxattr(const char *path, const char *name, const void *value,
		     size_t size, int flags);
int64_t sys_lsetxattr(const char *path, const char *name, const void *value,
		      size_t size, int flags);
int64_t sys_fsetxattr(int fd, const char *name, const void *value, size_t size,
		      int flags);
int64_t sys_getxattr(const char *path, const char *name, void *value,
		     size_t size);
int64_t sys_lgetxattr(const char *path, const char *name, void *value,
		      size_t size);
int64_t sys_fgetxattr(int fd, const char *name, void *value, size_t size);
int64_t sys_listxattr(const char *path, char *list, size_t size);
int64_t sys_llistxattr(const char *path, char *list, size_t size);
int64_t sys_flistxattr(int fd, char *list, size_t size);
int64_t sys_removexattr(const char *path, const char *name);
int64_t sys_lremovexattr(const char *path, const char *name);
int64_t sys_fremovexattr(int fd, const char *name);
