/**
 * IR0 Kernel — Core system software
 * Copyright (C) 2026  Iván Rodriguez
 *
 * This file is part of the IR0 Operating System.
 * Distributed under the terms of the GNU General Public License v3.0.
 * See the LICENSE file in the project root for full license information.
 *
 * File: sigtramp.c
 * Description: Map the ISA rt_sigreturn trampoline page at exec so handlers
 *              installed without SA_RESTORER can return (Linux arm64
 *              setup_return() falls back to the vDSO sigtramp).
 */

/* SPDX-License-Identifier: GPL-3.0-only */

#include <ir0/sigtramp.h>
#include <ir0/errno.h>
#include <ir0/mman.h>
#include <ir0/vma.h>

static const uint8_t sigtramp_code[] = IR0_ARCH_SIGTRAMP_CODE;

static struct vm_special_mapping sigtramp_mapping = {
	.name = "[sigpage]",
	.data = sigtramp_code,
	.len = sizeof(sigtramp_code),
};

int sigtramp_map(struct process *proc)
{
	if (!sigtramp_addr())
		return -ENOSYS;
	return install_special_mapping(proc, (uintptr_t)sigtramp_addr(),
				       PROT_READ | PROT_EXEC, &sigtramp_mapping);
}
