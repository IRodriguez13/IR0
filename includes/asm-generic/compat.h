/* SPDX-License-Identifier: GPL-3.0-only */
/* An ISA that runs programs of one ABI only: the kernel's own. */

#pragma once

/* 1 in a system call of the 32-bit ABI, 0 in one of the kernel's own. */
static inline int in_compat_syscall(void)
{
	return 0;
}
