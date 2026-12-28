/* SPDX-License-Identifier: GPL-3.0-only */
/**
 * IR0 Kernel — Core system software
 * Copyright (C) 2025–2026  Iván Rodriguez
 *
 * This file is part of the IR0 Operating System.
 * Distributed under the terms of the GNU General Public License v3.0.
 * See the LICENSE file in the project root for full license information.
 *
 * File: copy_user.h
 * Description: Portable kernel↔userspace copy facade (multi-ISA).
 *
 * Contract: never memcpy/memset/strncpy or direct dereference of a userspace
 * pointer. Always copy_to_user / copy_from_user / clear_user (or
 * copy_*_user_mm for a non-current mm); each validates its range and
 * returns -EFAULT, so callers do not check the pointer first. Kernel
 * threads (dbgshell/ktest) pass kernel buffers through the same calls.
 */

#ifndef _IR0_COPY_USER_H
#define _IR0_COPY_USER_H

#include <stddef.h>
#include <stdint.h>
#include <ir0/mm.h>
#include <ir0/errno.h>

/* access_process_vm() @gup_flags (Linux FOLL_*). */
#define FOLL_WRITE 0x01
#define FOLL_FORCE 0x10

struct process;

/**
 * copy_to_user - Copy data from kernel to user space
 * @dst: Destination address in user space
 * @src: Source address in kernel space
 * @n: Number of bytes to copy
 *
 * Returns: 0 on success, -EFAULT on error
 */
int copy_to_user(void *dst, const void *src, size_t n);

/**
 * copy_from_user - Copy data from user space to kernel
 * @dst: Destination address in kernel space
 * @src: Source address in user space
 * @n: Number of bytes to copy
 *
 * Returns: 0 on success, -EFAULT on error
 */
int copy_from_user(void *dst, const void *src, size_t n);

/**
 * copy_struct_from_user - Copy a structure whose size grows with the ABI
 * @dst: the kernel's structure, of @ksize bytes
 * @src: the program's, of @usize bytes
 *
 * Fields the program does not have are 0. Returns -E2BIG when it gives one
 * the kernel does not have a value other than 0, -EFAULT on a bad address
 * (Linux).
 */
int copy_struct_from_user(void *dst, size_t ksize, const void *src, size_t usize);

/**
 * cmpxchg_user - Atomic compare and exchange of an aligned user word
 * @uaddr: the word, atomic against userspace and other callers
 * @old: what it must hold; receives what it held
 * @new_value: what it holds afterwards if it was @old
 *
 * Returns: 0 whether or not it was exchanged, -EFAULT on a bad address
 */
int cmpxchg_user(uint32_t *uaddr, uint32_t *old, uint32_t new_value);

/**
 * clear_user - Zero @n bytes at userspace @dst (COW-safe via region walk).
 * Returns: 0 on success, -EFAULT on error.
 */
int clear_user(void *dst, size_t n);

/**
 * strncpy_from_user - Copy a NUL-terminated string from userspace (Linux).
 * @dst: kernel destination, at least @count bytes
 * @src: userspace source
 * @count: maximum number of bytes to copy, including the NUL
 *
 * Never reads past the page holding the terminator.
 * Returns: the string length (without the NUL) on success; @count when no
 * NUL was found in @count bytes (@dst is then not terminated); -EFAULT on
 * a bad or unmapped source.
 */
long strncpy_from_user(char *dst, const char *src, long count);

/**
 * access_ok - Check a syscall pointer argument before using it
 * @addr: userspace pointer
 * @size: bytes the syscall will access at @addr
 *
 * For a user process, [@addr, @addr + @size) must lie in the ISA user VA
 * window; mapping and permissions are checked by the copy itself. Kernel
 * threads (KERNEL_MODE: dbgshell, ktest) pass kernel buffers to syscalls and
 * always pass, as copy_{to,from}_user() accept them.
 * It is the one public user-pointer predicate: use it only where nothing
 * is copied (a stored pointer, a futex wake, a buffer that a later wait
 * fills); a copy validates its own range. Mapping ranges use
 * mm_user_range_mappable() from <ir0/mm.h>.
 * Returns: 1 if valid, 0 otherwise.
 */
int access_ok(const void *addr, size_t size);

/*
 * Copies against an explicit address space (Linux access_remote_vm analogue)
 * for callers that must reach a process other than current, or a root that
 * is not active yet: ELF load, signal frames, exit/wait bookkeeping.
 * They walk @root; only user-accessible leaves inside the ISA user VA window
 * are touched, and a write needs a writable leaf or a COW one, which it
 * breaks like a write fault. Fill a mapping before making it read-only.
 * Returns: 0 on success, -EFAULT on error.
 */
int copy_to_user_mm(address_space_root_t root, uintptr_t dst, const void *src,
		    size_t n);
int copy_from_user_mm(address_space_root_t root, uintptr_t src, void *dst,
		      size_t n);
int clear_user_mm(address_space_root_t root, uintptr_t dst, size_t n);
int cmpxchg_user_mm(address_space_root_t root, uintptr_t uaddr, uint32_t *old,
		    uint32_t new_value);

/*
 * Read or, with FOLL_WRITE, write @len bytes of @t at @addr (Linux
 * access_process_vm()), faulting pages in as @t would. FOLL_FORCE reaches
 * private mappings the protection forbids: a write there goes to a private
 * copy, which stays read-only (ptrace breakpoints). Returns the bytes done.
 */
int access_process_vm(struct process *t, uintptr_t addr, void *buf, size_t len,
		      unsigned int gup_flags);

#endif /* _IR0_COPY_USER_H */
