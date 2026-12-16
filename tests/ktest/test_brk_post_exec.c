/**
 * IR0 Kernel — Core system software
 * Copyright (C) 2026  Iván Rodriguez
 *
 * This file is part of the IR0 Operating System.
 * Distributed under the terms of the GNU General Public License v3.0.
 * See the LICENSE file in the project root for full license information.
 *
 * File: test_brk_post_exec.c
 * Description: ktest — Linux brk ABI after ELF-style initial break
 */

/* SPDX-License-Identifier: GPL-3.0-only */

#include <tests/ktest/ktest_harness.h>
#include <kernel/entry/syscalls.h>
#include <ir0/paging.h>
#include <ir0/process.h>
#include <config.h>
#include <stdint.h>

#define KTEST_INITIAL_BRK 0x453000UL
#define KTEST_BRK_GROW 0x2000UL
#define KTEST_BRK_ACROSS_6M 0x601000UL

static int ktest_pte_state(uintptr_t va, uint64_t *flags)
{
	if (!process_get_current() || !process_pgd(process_get_current()))
		return 0;
	return is_page_mapped_in_directory(process_pgd(process_get_current()), va,
					   flags) == 1;
}

static int ktest_pte_user(uintptr_t va)
{
	uint64_t flags = 0;

	if (!ktest_pte_state(va, &flags))
		return 0;
	return (flags & PAGE_USER) != 0;
}

/* Nothing before the first access, a USER page after it (demand paging). */
static int ktest_demand_paged(uintptr_t va)
{
	uint8_t byte = 1;

	if (ktest_pte_user(va))
		return 0;
	if (copy_from_user_mm(process_pgd(process_get_current()), va, &byte,
			      sizeof(byte)) != 0 || byte != 0)
		return 0;
	return ktest_pte_user(va);
}

void ktest_brk_post_exec(void)
{
	uint64_t saved_start;
	uint64_t saved_end;
	int64_t cur;
	int64_t grown;

	KTEST_BEGIN("brk_post_exec");

	saved_start = process_heap_start(process_get_current());
	saved_end = process_heap_end(process_get_current());

	process_set_heap_start(process_get_current(), KTEST_INITIAL_BRK);
	process_set_heap_end(process_get_current(), KTEST_INITIAL_BRK);

	cur = sys_brk(NULL);
	KASSERT_EQ((uint64_t)cur, KTEST_INITIAL_BRK);

	grown = sys_brk((void *)(KTEST_INITIAL_BRK + KTEST_BRK_GROW));
	KASSERT_EQ((uint64_t)grown, KTEST_INITIAL_BRK + KTEST_BRK_GROW);
	KASSERT(ktest_demand_paged(KTEST_INITIAL_BRK));
	KASSERT(ktest_demand_paged(KTEST_INITIAL_BRK + 0x1000UL));

	grown = sys_brk((void *)KTEST_BRK_ACROSS_6M);
	KASSERT_EQ((uint64_t)grown, KTEST_BRK_ACROSS_6M);
	KASSERT(ktest_demand_paged(0x600000UL));
	KASSERT_EQ(sys_brk((void *)KTEST_INITIAL_BRK), KTEST_INITIAL_BRK);
	KASSERT(!ktest_pte_state(0x600000UL, NULL));

	process_set_heap_start(process_get_current(), saved_start);
	process_set_heap_end(process_get_current(), saved_end);
	KASSERT_EQ(process_heap_start(process_get_current()), saved_start);
	KASSERT_EQ(process_heap_end(process_get_current()), saved_end);

	KTEST_END();
}

void ktest_brk_linux_fail_returns_current(void)
{
	uint64_t saved_start;
	uint64_t saved_end;
	int64_t cur;
	int64_t ret;

	KTEST_BEGIN("brk_linux_fail_returns_current");

	saved_start = process_heap_start(process_get_current());
	saved_end = process_heap_end(process_get_current());

	process_set_heap_start(process_get_current(), KTEST_INITIAL_BRK);
	process_set_heap_end(process_get_current(), KTEST_INITIAL_BRK);

	cur = sys_brk(NULL);
	KASSERT_EQ((uint64_t)cur, KTEST_INITIAL_BRK);

	/* Below heap_lo: Linux keeps the old break (not -EFAULT). */
	ret = sys_brk((void *)(KTEST_INITIAL_BRK - 1UL));
	KASSERT_EQ((uint64_t)ret, (uint64_t)cur);

	/* Past USER_HEAP_MAX_SIZE: same contract. */
	ret = sys_brk((void *)(KTEST_INITIAL_BRK + USER_HEAP_MAX_SIZE +
			       PAGE_SIZE_4KB));
	KASSERT_EQ((uint64_t)ret, (uint64_t)cur);
	KASSERT_EQ((uint64_t)sys_brk(NULL), (uint64_t)cur);

	process_set_heap_start(process_get_current(), saved_start);
	process_set_heap_end(process_get_current(), saved_end);

	KTEST_END();
}
