/**
 * IR0 Kernel — Core system software
 * Copyright (C) 2026  Iván Rodriguez
 *
 * File: memfd.h
 * Description: memfd_create + MAP_SHARED fd mmap (POSIX shm / X11 fd path).
 */

/* SPDX-License-Identifier: GPL-3.0-only */

#pragma once

#include <ir0/mm.h>
#include <ir0/types.h>
#include <stddef.h>
#include <stdint.h>

#define IR0_MFD_CLOEXEC 0x0001u

struct ir0_memfd;

int64_t sys_memfd_create(const char *uname, unsigned int flags);
int ir0_memfd_ftruncate(struct ir0_memfd *m, size_t length);
int ir0_memfd_mmap(struct ir0_memfd *m, address_space_root_t root, uintptr_t va,
		   size_t length, off_t offset, uint64_t page_flags);
/* Copy to or from the user @buf at @pos; a write past the end grows it. */
int64_t ir0_memfd_pread(struct ir0_memfd *m, void *buf, size_t count,
			uint64_t pos);
int64_t ir0_memfd_pwrite(struct ir0_memfd *m, const void *buf, size_t count,
			 uint64_t pos);
size_t ir0_memfd_size(const struct ir0_memfd *m);
