/* SPDX-License-Identifier: GPL-3.0-only */
/**
 * IR0 Kernel — Core system software
 * Copyright (C) 2025  Iván Rodriguez
 *
 * This file is part of the IR0 Operating System.
 * Distributed under the terms of the GNU General Public License v3.0.
 * See the LICENSE file in the project root for full license information.
 *
 * File: procfs.h
 * Description: IR0 kernel source/header file
 */

// SPDX-License-Identifier: GPL-3.0-only
/**
 * IR0 Kernel — Simple /proc filesystem
 * Copyright (C) 2025  Iván Rodriguez
 *
 * File: procfs.h
 * Description: Minimal /proc filesystem - on-demand, no mounting
 */

#pragma once

#include <stdint.h>
#include <stdbool.h>
#include <stddef.h>
#include <ir0/stat.h>
#include <ir0/types.h>
#include <ir0/vfs.h>

/* /proc filesystem interface */
bool is_proc_path(const char *path);
int proc_stat(const char *path, stat_t *st);
struct ns_cred;

/* A write to @path is judged by who opened the file as well. */
bool proc_judges_opener(const char *path);
/* That write, whole: 0 or a negative errno. */
int proc_write_opened(const char *path, const struct ns_cred *opener,
		      const char *buf, size_t count, off_t offset);

int proc_access_path(const char *path);
int proc_pid_get_owner(pid_t pid, uid_t *uid, gid_t *gid);

/* Path-based readdir for /proc, /proc/pid, /proc/pid/N (vfs_dirent batch). */
int proc_readdir(const char *path, struct vfs_dirent *entries, int max_entries);

/* Path resolution and the readers the in-kernel procfs tests call. */
int proc_pid_auxv_read(char *buf, size_t count, pid_t pid);
int proc_pid_environ_read(char *buf, size_t count, pid_t pid);
int proc_readlink(const char *path, char *buf, size_t buflen);
/* A link /proc/@name to @dest (Linux proc_symlink()), added at boot. */
int proc_symlink(const char *name, const char *dest);
/*
 * @path is /proc/<pid>/fd/<n> (Linux proc_fd_link(), a magic link): 0 with
 * the pid (-1 for the caller) and the descriptor, else -ENOENT.
 */
int proc_fd_link_parse(const char *path, pid_t *pid_out, int *fd_out);
/*
 * The magic links to a namespace (Linux proc_ns_get_link()): @path is
 * /proc/<pid>/ns/<kind>, or /proc/<pid>/fd/<n> of an open file of one. The
 * nsfs inode, referenced: 0, -errno, or 1 when @path is no such link.
 */
int proc_ns_link_inode(const char *path, struct inode **out);
/* open(2) of that link: an fd of the namespace itself, -errno or 1. */
int proc_ns_link_open(const char *path, int flags);
/* stat(2) through that link: 0, -errno or 1. */
int proc_ns_link_stat(const char *path, stat_t *st);
const char *proc_resolve_path(const char *path, pid_t *pid_out);
int proc_is_virtual_subdir(const char *path);
