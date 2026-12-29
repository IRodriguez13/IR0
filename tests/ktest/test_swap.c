/* SPDX-License-Identifier: GPL-3.0-only */
/**
 * IR0 Kernel — Core system software
 * Copyright (C) 2026  Iván Rodriguez
 *
 * File: test_swap.c
 * Description: ktest — SWAPSPACE2 header, area install/remove, slot refs.
 */

#include <tests/ktest/ktest_harness.h>

#include <asm/pgtable.h>
#include <ir0/errno.h>
#include <ir0/process.h>
#include <ir0/signals.h>
#include <ir0/swap.h>
#include <string.h>

void ktest_swap_header_and_area(void)
{
	unsigned char page[IR0_SWAP_PAGE_SIZE];
	struct ir0_swap_header_info hdr;
	struct ir0_swap_extent ext;
	unsigned type;
	uint64_t offset;

	KTEST_BEGIN("swap_header_and_area");

	memset(page, 0, sizeof(page));
	KASSERT(ir0_swap_parse_header(page, sizeof(page), &hdr) == -EINVAL);

	page[1024] = 1;
	page[1028] = 8;
	memcpy(page + IR0_SWAP_PAGE_SIZE - 10, IR0_SWAP_MAGIC, 10);
	KASSERT(ir0_swap_parse_header(page, sizeof(page), &hdr) == 0);
	KASSERT_EQ(hdr.last_page, 8U);
	/* mkswap of 512 MiB; an area past the limit is truncated to it. */
	page[1028] = 0xff;
	page[1029] = 0xff;
	page[1030] = 0x01;
	KASSERT(ir0_swap_parse_header(page, sizeof(page), &hdr) == 0);
	KASSERT_EQ(hdr.last_page, 0x1ffffU);
	memset(page + 1028, 0xff, 4);
	KASSERT(ir0_swap_parse_header(page, sizeof(page), &hdr) == 0);
	KASSERT_EQ(hdr.last_page, IR0_SWAP_MAX_PAGES - 1U);
	memset(page + 1028, 0, 4);
	page[1028] = 8;

	ext.file_page = 0;
	ext.phys_lba = 16;
	ext.nr_pages = 9;
	KASSERT(ir0_swap_area_install("/ktest-swap", IR0_SWAP_KIND_BLOCK, 0, 2,
				      &ext, 1, 8) == 0);
	KASSERT(ir0_swap_path_busy("/ktest-swap") == 1);
	KASSERT(ir0_swap_slot_alloc(&type, &offset, 1) == 1);
	KASSERT(ir0_swap_slot_get(type, offset) == 0);
	KASSERT(ir0_swap_slot_put(type, offset) == 0);
	KASSERT(ir0_swap_slot_put(type, offset) == 0);
	KASSERT(ir0_swap_area_remove("/ktest-swap") == 0);
	KASSERT(ir0_swap_path_busy("/ktest-swap") == 0);

	{
		uint64_t pte = mm_make_swap_pte(2, 7);

		KASSERT(!mm_pte_present(pte));
		KASSERT(mm_pte_is_swap(pte));
		mm_pte_swap_decode(pte, &type, &offset);
		KASSERT_EQ(2U, type);
		KASSERT_EQ(7ULL, offset);
	}

	KTEST_END();
}

/*
 * A slot that no task gives back: swapoff(2) waits for it, a signal ends the
 * wait, and the area is then as it was.
 */
void ktest_swapoff_signal_keeps_area(void)
{
	static char text[1024];
	process_t *self = process_get_current();
	struct ir0_swap_extent ext = { .file_page = 0, .phys_lba = 16, .nr_pages = 9 };
	uint64_t saved_pending;
	uint64_t saved_mask;
	uint64_t held;
	uint64_t next;
	unsigned type;
	unsigned next_type;

	KTEST_BEGIN("swapoff_signal_keeps_area");
	KASSERT(self != NULL);
	if (!self)
	{
		KTEST_END();
		return;
	}
	/* The first to be used, whatever other areas there are. */
	KASSERT_EQ(ir0_swap_area_install("/ktest-held", IR0_SWAP_KIND_BLOCK, 0, 2,
					 &ext, 1, 8), 0);
	KASSERT_EQ(ir0_swap_slot_alloc(&type, &held, 1), 1);

	saved_pending = self->signal_pending;
	saved_mask = self->signal_mask;
	self->signal_mask &= ~SIGNAL_MASK(SIGUSR1);
	self->signal_pending |= SIGNAL_MASK(SIGUSR1);
	KASSERT_EQ(ir0_swap_area_remove("/ktest-held"), -ERESTARTSYS);
	self->signal_pending = saved_pending;
	self->signal_mask = saved_mask;

	KASSERT_EQ(ir0_swap_path_busy("/ktest-held"), 1);
	KASSERT(ir0_swap_format_proc(text, sizeof(text)) > 0);
	KASSERT(strstr(text, "/ktest-held") != NULL);
	KASSERT_EQ(ir0_swap_slot_busy(type), 1);
	/* It gives slots again. */
	KASSERT_EQ(ir0_swap_slot_alloc(&next_type, &next, 1), 1);
	KASSERT_EQ(next_type, type);
	KASSERT_EQ(ir0_swap_slot_put(next_type, next), 0);
	KASSERT_EQ(ir0_swap_slot_put(type, held), 0);
	KASSERT_EQ(ir0_swap_area_remove("/ktest-held"), 0);
	KASSERT_EQ(ir0_swap_path_busy("/ktest-held"), 0);
	KTEST_END();
}
