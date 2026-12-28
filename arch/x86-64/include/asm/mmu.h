/* SPDX-License-Identifier: GPL-3.0-only */
/* What an x86-64 address space has besides its page tables: the LDT. */

#pragma once

#include <stdint.h>
#include <ir0/mutex.h>

struct ldt_struct;
struct mm_struct;

struct mm_context
{
	/* Whole and constant once installed; NULL until modify_ldt(2). */
	struct ldt_struct *ldt;
	/* Who reads or replaces it; mmap_lock goes inside (copy_*_user). */
	struct mutex ldt_lock;
};

void mm_context_init(struct mm_struct *mm);
/* fork(2): @mm, that nobody runs yet, gets a copy. 0 or -ENOMEM. */
int mm_context_dup(struct mm_struct *mm, struct mm_struct *old);
/* The last user of @mm is gone, or execs a new image in it. */
void mm_context_destroy(struct mm_struct *mm);

int64_t sys_modify_ldt(int func, void *ptr, unsigned long bytecount);
