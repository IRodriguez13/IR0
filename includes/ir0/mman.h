/* SPDX-License-Identifier: GPL-3.0-only */
/**
 * IR0 Kernel — Core system software
 * Copyright (C) 2026  Iván Rodriguez
 *
 * File: mman.h
 * Description: Linux-compatible memory mapping flags shared by kernel code.
 */

#pragma once

#define PROT_NONE     0x0
#define PROT_READ     0x1
#define PROT_WRITE    0x2
#define PROT_EXEC     0x4
/* Accepted by mprotect(2) and ignored (Linux asm-generic/mman-common.h). */
#define PROT_SEM      0x8

#define MAP_SHARED    0x01
#define MAP_PRIVATE   0x02
#define MAP_SHARED_VALIDATE 0x03
/* Mapping type bits: exactly one of the three types above. */
#define MAP_TYPE      0x0f
#define MAP_FIXED     0x10
#define MAP_ANONYMOUS 0x20
/* Linux asm-generic/mman-common.h: do not charge commit for this mapping. */
#define MAP_NORESERVE 0x4000
/* Both fault the whole mapping in at mmap(2) time. */
#define MAP_LOCKED    0x2000
#define MAP_POPULATE  0x8000
/* MAP_FIXED, but EEXIST where something is mapped. */
#define MAP_FIXED_NOREPLACE 0x100000

/* mremap(2) flags */
#define MREMAP_MAYMOVE   1
#define MREMAP_FIXED     2
#define MREMAP_DONTUNMAP 4

/* msync(2) flags (Linux asm-generic/mman-common.h). */
#define MS_ASYNC      1
#define MS_INVALIDATE 2
#define MS_SYNC       4

#define MCL_CURRENT   1
#define MCL_FUTURE    2
#define MCL_ONFAULT   4
#define MLOCK_ONFAULT 1
