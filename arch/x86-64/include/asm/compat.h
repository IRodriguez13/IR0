/* SPDX-License-Identifier: GPL-3.0-only */
/* The 32-bit ABI of x86-64: i386 (Linux arch/x86/include/asm/compat.h). */

#pragma once

#include <ir0/stat.h>

/* Linux IA32_PAGE_OFFSET: where the addresses of a 32-bit program end. */
#define COMPAT_TASK_SIZE 0xffffe000UL

/*
 * 1 in a system call of the 32-bit ABI (int $0x80), whatever the program is:
 * the structures it points to have the layouts of i386.
 */
int in_compat_syscall(void);

/* Write @stat as the struct stat64 of i386 to user memory. 0 or -EFAULT. */
int cp_stat64(void *ubuf, const stat_t *stat);
