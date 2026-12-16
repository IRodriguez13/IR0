/**
 * IR0 Kernel — Core system software
 * Copyright (C) 2026  Iván Rodriguez
 *
 * This file is part of the IR0 Operating System.
 * Distributed under the terms of the GNU General Public License v3.0.
 * See the LICENSE file in the project root for full license information.
 *
 * File: exec_vdso.c
 * Description: Map built-in vDSO (AT_SYSINFO_EHDR) for the clock_gettime fast path (vdso(7)).
 */

/* SPDX-License-Identifier: GPL-3.0-only */

#include <ir0/vdso.h>
#include <ir0/errno.h>
#include <ir0/vma.h>

int vdso_map(struct process *proc)
{
	if (!vdso_have())
		return -ENOSYS;
	/*
	 * The whole ELF file, so that AT_SYSINFO_EHDR points at a valid header
	 * and the addresses in it hold (see the arch vdso linker script).
	 */
	return install_special_mapping(proc, (uintptr_t)vdso_user_base(),
				       vdso_blob_start(), vdso_blob_size());
}
