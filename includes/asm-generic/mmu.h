/* SPDX-License-Identifier: GPL-3.0-only */
/* An ISA whose address spaces are their page tables and nothing else. */

#pragma once

#include <stdint.h>
#include <ir0/errno.h>

struct mm_struct;

struct mm_context
{
};

static inline void mm_context_init(struct mm_struct *mm)
{
	(void)mm;
}

static inline int mm_context_dup(struct mm_struct *mm, struct mm_struct *old)
{
	(void)mm;
	(void)old;
	return 0;
}

static inline void mm_context_destroy(struct mm_struct *mm)
{
	(void)mm;
}

/* modify_ldt(2) is x86's. */
static inline int64_t sys_modify_ldt(int func, void *ptr,
				     unsigned long bytecount)
{
	(void)func;
	(void)ptr;
	(void)bytecount;
	return -ENOSYS;
}
