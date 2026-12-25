/**
 * IR0 Kernel — Core system software
 * Copyright (C) 2026  Iván Rodriguez
 *
 * This file is part of the IR0 Operating System.
 * Distributed under the terms of the GNU General Public License v3.0.
 * See the LICENSE file in the project root for full license information.
 *
 * File: exec_vdso.c
 * Description: The vDSO and its [vvar] clock page, mapped at exec (vdso(7)).
 */

/* SPDX-License-Identifier: GPL-3.0-only */

#include <ir0/vdso.h>
#include <ir0/abi/vdso_data.h>
#include <ir0/errno.h>
#include <ir0/mman.h>
#include <ir0/mm_alloc.h>
#include <ir0/page.h>
#include <ir0/pmm.h>
#include <ir0/timekeeping.h>
#include <ir0/vma.h>
#include <string.h>

static uintptr_t vvar_frame;

static struct vm_special_mapping vvar_mapping = {
	.name = "[vvar]",
};

/* The whole ELF file, so that AT_SYSINFO_EHDR points at a valid header. */
static struct vm_special_mapping vdso_mapping = {
	.name = "[vdso]",
};

void vdso_init(void)
{
	if (!vdso_have())
		return;
	vvar_frame = mm_alloc_frame(MM_ALLOC_DIRECT_RECLAIM);
	if (!vvar_frame)
		return;
	memset(phys_to_virt(vvar_frame), 0, PAGE_SIZE_4KB);
	vvar_mapping.pages = &vvar_frame;
	vvar_mapping.npages = 1;
	vdso_mapping.data = vdso_blob_start();
	vdso_mapping.len = vdso_blob_size();
	timekeeping_set_vdso_data(phys_to_virt(vvar_frame));
}

int vdso_map(struct process *proc)
{
	int ret;

	if (!vvar_frame)
		return -ENOSYS;
	ret = install_special_mapping(proc, (uintptr_t)vdso_vvar_base(),
				      PROT_READ, &vvar_mapping);
	if (ret != 0)
		return ret;
	return install_special_mapping(proc, (uintptr_t)vdso_user_base(),
				       PROT_READ | PROT_EXEC, &vdso_mapping);
}
