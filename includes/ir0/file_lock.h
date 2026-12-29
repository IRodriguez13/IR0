/**
 * IR0 Kernel — Core system software
 * Copyright (C) 2026  Iván Rodriguez
 *
 * This file is part of the IR0 Operating System.
 * Distributed under the terms of the GNU General Public License v3.0.
 * See the LICENSE file in the project root for full license information.
 *
 * File: file_lock.h
 * Description: POSIX byte-range record locks (fcntl F_GETLK/F_SETLK/F_SETLKW).
 */

/* SPDX-License-Identifier: GPL-3.0-only */

#pragma once

#include <stdint.h>

struct vfs_file;

/*
 * Linux uapi struct flock (asm-generic, both ISAs): on a 64-bit kernel it is
 * also struct flock64, so F_GETLK64 and friends
 * do not exist there (get_flock() in <ir0/fs_compat.h>).
 */
struct linux_flock
{
	short l_type;
	short l_whence;
	int64_t l_start;
	int64_t l_len;
	int32_t l_pid;
};

_Static_assert(sizeof(struct linux_flock) == 32, "struct flock is 32 bytes");

/*
 * fcntl(2) lock command @cmd (F_GETLK, F_SETLK, F_SETLKW and their F_OFD_
 * forms) on @f for lock owner @owner (the caller's files_struct, Linux
 * fl_owner = current->files; an OFD lock is owned by @f), with the lock
 * @l, that F_GETLK changes. Returns 0 or -errno. @f is NULL for a
 * descriptor that is not an open file: ENOLCK once the arguments check.
 */
int fcntl_lock(struct vfs_file *f, const void *owner, unsigned int cmd,
	       struct linux_flock *l);

/*
 * A descriptor of @f owned by @owner is being closed: drop every POSIX
 * lock @owner holds on the file (Linux locks_remove_posix()). The exit
 * path closes every descriptor, so it releases them too.
 */
void locks_remove_posix(struct vfs_file *f, const void *owner);

/*
 * flock(2): LOCK_SH, LOCK_EX or LOCK_UN on the open file @f. A conflict
 * sleeps until the lock is free or a signal comes (-ERESTARTSYS); with
 * LOCK_NB it is -EAGAIN.
 */
int flock_file(struct vfs_file *f, int operation);

/* The last reference to the open file @f goes: drop its OFD and flock locks. */
void locks_remove_file(struct vfs_file *f);
