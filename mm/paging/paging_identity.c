/**
 * IR0 Kernel — Core system software
 * Copyright (C) 2026  Iván Rodriguez
 *
 * This file is part of the IR0 Operating System.
 * Distributed under the terms of the GNU General Public License v3.0.
 * See the LICENSE file in the project root for full license information.
 *
 * File: paging_identity.c
 * Description: Supervisor identity maps (4 KiB, 2 MiB, Device) and user page-table reclaim.
 */

/* SPDX-License-Identifier: GPL-3.0-only */

#include <ir0/page_table_pool.h>
#include <ir0/paging.h>
#include "paging_internal.h"

int map_supervisor_identity_low(address_space_root_t root, uint64_t start,
				uint64_t end)
{
    uint64_t va;

    if (!root || end <= start)
        return -1;

    start &= ~(uint64_t)(PAGE_SIZE_4KB - 1);
    end = (end + PAGE_SIZE_4KB - 1) & ~(uint64_t)(PAGE_SIZE_4KB - 1);

    for (va = start; va < end; va += PAGE_SIZE_4KB)
    {
        /*
         * IRQ/syscall entry runs kernel text under process address-space root; omit execute-never on
         * the identity map (Linux keeps kernel text executable in every mm).
         */
        if (map_page_in_directory(root, va, va,
                                  PAGE_PRESENT | PAGE_RW | PAGE_EXEC) != 0)
            return -1;
    }

    return 0;
}

void paging_reclaim_user_tables(address_space_root_t root)
{
    size_t i4;
    size_t entries;

    if (!root)
        return;
    entries = mm_table_entries();
    if (entries == 0)
        return;

    for (i4 = 0; i4 < (size_t)mm_user_root_slots(); i4++)
    {
        uint64_t root_entry = root[i4];
        uint64_t *level1_table;
        size_t i3;

        if (!mm_pte_present(root_entry) || paging_entry_large(root_entry))
            continue;

        level1_table = paging_entry_table(root_entry);
        if (!level1_table)
            continue;

		for (i3 = 0; i3 < entries; i3++)
        {
            uint64_t level1_entry = level1_table[i3];
            uint64_t *level2_table;
            size_t i2;

            if (!mm_pte_present(level1_entry) || paging_entry_large(level1_entry))
                continue;

            level2_table = paging_entry_table(level1_entry);
            if (!level2_table)
                continue;

			for (i2 = 0; i2 < entries; i2++)
            {
                uint64_t level2_entry = level2_table[i2];
                uint64_t *level3_table;
                size_t i1;

                if (!mm_pte_present(level2_entry))
                    continue;

                /* Supervisor 2 MiB block: drop the entry only (not a table). */
                if (paging_entry_large(level2_entry))
                {
                    level2_table[i2] = 0;
                    continue;
                }

                level3_table = paging_entry_table(level2_entry);
                if (!level3_table)
                    continue;

				for (i1 = 0; i1 < entries; i1++)
                    level3_table[i1] = 0;

                level2_table[i2] = 0;
                ir0_mm_free_table_frame(paging_entry_pfn(level2_entry));
            }

            level1_table[i3] = 0;
            ir0_mm_free_table_frame(paging_entry_pfn(level1_entry));
        }

        root[i4] = 0;
        ir0_mm_free_table_frame(paging_entry_pfn(root_entry));
    }
}


/* Free a user root and every user page table below it. */
void mm_destroy_user_root(address_space_root_t root)
{
	if (!root)
		return;
	paging_reclaim_user_tables(root);
	paging_ir0_mm_note_root_freed(virt_to_phys(root));
	page_table_frame_free(virt_to_phys(root));
}
