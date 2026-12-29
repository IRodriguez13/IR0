/* SPDX-License-Identifier: GPL-3.0-only */
/* An ISA that runs programs of one ABI only: the kernel's own. */

#pragma once

#include <ir0/errno.h>
#include <ir0/stat.h>

/* No address is of a 32-bit program. */
#define COMPAT_TASK_SIZE 0UL

/* 1 in a system call of the 32-bit ABI, 0 in one of the kernel's own. */
static inline int in_compat_syscall(void)
{
	return 0;
}

static inline int cp_stat64(void *ubuf, const stat_t *stat)
{
	(void)ubuf;
	(void)stat;
	return -EFAULT;
}
