/* SPDX-License-Identifier: GPL-3.0-only */
/**
 * IR0 Kernel — Core system software
 * Copyright (C) 2026  Iván Rodriguez
 *
 * File: vmalloc.h
 * Description: Virtually contiguous kernel mappings of scattered frames
 * (Linux <linux/vmalloc.h>). Frames are physical addresses: IR0 has no
 * struct page.
 */

#pragma once

#include <ir0/paging.h>
#include <stddef.h>
#include <stdint.h>

/* Linux VM_MAP: the area maps frames its caller owns. */
#define VM_MAP		0x00000004UL

/* Linux PAGE_KERNEL: cached, readable and writable, not executable. */
#define PAGE_KERNEL	(PAGE_PRESENT | PAGE_RW)

/* The window, made at boot before any process root copies the kernel half. */
int vmalloc_init(void);

/*
 * Map @count frames (@pages: physical addresses) at contiguous kernel
 * addresses with @prot. Each frame gets a reference that vunmap() drops,
 * so the caller may free its own while the mapping lives. NULL: no room,
 * no memory, or no window on this platform.
 */
void *vmap(const uintptr_t *pages, unsigned int count, unsigned long flags, uint64_t prot);
/* Undo vmap() at @addr, on every CPU. NULL does nothing. */
void vunmap(const void *addr);

/* @size bytes of new frames, mapped contiguously; vzalloc() zeroes them. */
void *vmalloc(size_t size);
void *vzalloc(size_t size);
/*
 * @size zeroed bytes from kmalloc(), or from vzalloc() when that is much to
 * ask for in one piece (Linux kvzalloc()). For what grows with its user.
 */
void *kvzalloc(size_t size);
/* Free what kvzalloc() returned. May sleep if is_vmalloc_addr(). */
void kvfree(const void *addr);
int is_vmalloc_addr(const void *addr);
/* Free what vmalloc() or vzalloc() returned. NULL does nothing. */
void vfree(const void *addr);
