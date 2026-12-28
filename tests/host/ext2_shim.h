/**
 * IR0 Kernel — Core system software
 * Copyright (C) 2026  Iván Rodriguez
 *
 * This file is part of the IR0 Operating System.
 * Distributed under the terms of the GNU General Public License v3.0.
 * See the LICENSE file in the project root for full license information.
 *
 * File: ext2_shim.h
 * Description: the ext2 driver for a program that uses the host libc
 */

/* SPDX-License-Identifier: GPL-3.0-only */

#pragma once

#include <stddef.h>
#include <stdint.h>

struct e2_stat
{
	uint64_t size;
	unsigned int nlink;
};

struct e2_dirent
{
	char name[256];
	uint8_t type;
	uint64_t off;
	uint64_t ino;
};

/* The operations of the driver on the mounted image: 0 or -errno. */
int e2_mount(const char *image);
int e2_umount(void);
/* Writes fail after @writes more, as with the power cut; negative: none does. */
void e2_cut_after(int writes);
int e2_stat(const char *path, struct e2_stat *st);
int e2_mkdir(const char *path, unsigned int mode);
int e2_create(const char *path, unsigned int mode);
int e2_unlink(const char *path);
int e2_rmdir(const char *path);
int e2_link(const char *path, const char *name);
int e2_rename(const char *path, const char *name);
int e2_symlink(const char *target, const char *path);
int e2_readlink(const char *path, char *buf, size_t size);
int e2_readdir(const char *path, struct e2_dirent *entries, int max);
int e2_read(const char *path, void *buf, size_t count, size_t *done, long at);
int e2_write(const char *path, const void *buf, size_t count, size_t *done,
	     long at);
int e2_truncate(const char *path, size_t length);
/*
 * Every page swapon(2) of @path would use has, on the medium, 4096 bytes of
 * the file, in the order of the file. How many, or the error of the map
 * (-EINVAL for a hole), or -EIO when a page is something else.
 */
int e2_swap_pages(const char *path);
/* Who allocates: euid, egid, and CAP_SYS_RESOURCE or not. */
void e2_be(unsigned int euid, unsigned int egid, int resource);
int e2_bfree(uint32_t *free_blocks, uint32_t *reserved);
