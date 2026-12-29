/* SPDX-License-Identifier: GPL-3.0-only */
/* The 32-bit ABI of x86-64: i386 (Linux arch/x86/include/asm/compat.h). */

#pragma once

/*
 * 1 in a system call of the 32-bit ABI (int $0x80), whatever the program is:
 * the structures it points to have the layouts of i386.
 */
int in_compat_syscall(void);
