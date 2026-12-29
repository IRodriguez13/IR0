/* SPDX-License-Identifier: GPL-3.0-only */
/**
 * IR0 Kernel — Core system software
 * Copyright (C) 2025  Iván Rodriguez
 *
 * File: open_flags.h
 * Description: Linux open(2) ABI → IR0 internal open flags for VFS.
 *
 * Syscall entry (sys_open, sys_openat) must translate user flags with
 * linux_open_flags_to_ir0() before calling VFS or pseudo-fs open helpers.
 * VFS operates only on IR0_O_* values defined here.
 */

#ifndef _IR0_OPEN_FLAGS_H
#define _IR0_OPEN_FLAGS_H

#include <stdint.h>
#include <asm/fcntl.h>

/* File access modes (same numeric values as Linux accmode) */
#define IR0_O_RDONLY    0x0000
#define IR0_O_WRONLY    0x0001
#define IR0_O_RDWR      0x0002
#define IR0_O_ACCMODE   0x0003

/* IR0 internal status flags (includes/ir0/fcntl.h O_* aliases these) */
#define IR0_O_APPEND    0x0008
#define IR0_O_NONBLOCK  0x0800
#define IR0_O_CREAT     0x0100
#define IR0_O_EXCL      0x0200
#define IR0_O_TRUNC     0x0400
#define IR0_O_DIRECTORY 0x0200000
#define IR0_O_CLOEXEC   0x80000
#define IR0_O_NOFOLLOW  0x1000
/* Pipes only: pipe2(O_DIRECT) packet mode, reported by F_GETFL. */
#define IR0_O_DIRECT    0x1000000
/* O_PATH: the descriptor names a file; I/O on it is EBADF. */
#define IR0_O_PATH      0x2000000
/* O_NOATIME: owner or privilege only (no atime is kept to skip). */
#define IR0_O_NOATIME   0x4000000
/* O_TMPFILE: an unnamed regular file in the directory the path names. */
#define IR0_O_TMPFILE   0x8000000
/* O_NOCTTY: for open() of a terminal; F_GETFL does not report it. */
#define IR0_O_NOCTTY    0x10000000
/* O_LARGEFILE: open(2) sets it on 64-bit (Linux force_o_largefile()). */
#define IR0_O_LARGEFILE 0x20000000

/*
 * Linux open(2) status flag bits (uapi). Must not appear in flags passed
 * to vfs_open after translation. O_DIRECTORY, O_NOFOLLOW, O_LARGEFILE and
 * O_DIRECT differ per ISA and come from the build-selected <asm/fcntl.h>.
 */
#define LINUX_O_CREAT     0x0040U
#define LINUX_O_EXCL      0x0080U
#define LINUX_O_NOCTTY    0x0100U
#define LINUX_O_TRUNC     0x0200U
#define LINUX_O_APPEND    0x0400U
#define LINUX_O_NONBLOCK  0x0800U
#define LINUX_O_CLOEXEC   0x080000U
#define LINUX_O_ASYNC     0x002000U /* stored as is: no IR0 bit collides */
#define LINUX_O_PATH      0x200000U /* 010000000 */
#define LINUX_O_NOATIME   0x040000U /* 01000000 */
/* __O_TMPFILE; O_TMPFILE is __O_TMPFILE | O_DIRECTORY. */
#define LINUX___O_TMPFILE 0x400000U /* 020000000 */
/* O_DSYNC, and O_SYNC, which has it: taken, and not kept. */
#define LINUX_O_DSYNC     0x001000U /* 010000 */
#define LINUX_O_SYNC      0x101000U /* 04010000 */

/**
 * linux_open_flags_to_ir0 - Translate Linux open flags to IR0 VFS flags.
 * @linux_flags: Raw flags from userspace (Linux ABI).
 * Returns: IR0_O_* bitmask suitable for vfs_open and fd_table->flags.
 */
int linux_open_flags_to_ir0(int linux_flags);

/**
 * ir0_open_flags_to_linux - Translate IR0 status flags back to the Linux ABI.
 * @ir0_flags: fd_table->flags (IR0_O_* plus LINUX_O_ASYNC).
 * Returns: access mode and status flags as F_GETFL reports them.
 */
int ir0_open_flags_to_linux(int ir0_flags);

/**
 * ir0_open_flags_ok_for_vfs - Reject leaked Linux ABI status bits.
 * @flags: Flags after linux_open_flags_to_ir0().
 * Returns: 1 if safe for VFS, 0 if raw Linux bits leaked through.
 */
int ir0_open_flags_ok_for_vfs(int flags);

/**
 * ir0_open_flags_log_translation - Serial trace + OPEN_ABI_TRANSLATION_LAYER_OK.
 */
void ir0_open_flags_log_translation(int linux_raw, int ir0_flags);

#endif /* _IR0_OPEN_FLAGS_H */
