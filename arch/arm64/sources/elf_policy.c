/* SPDX-License-Identifier: GPL-3.0-only */
/**
 * IR0 Kernel — Core system software
 * Copyright (C) 2026  Iván Rodriguez
 *
 * File: elf_policy.c
 * Description: AArch64 ELF machine and relocation policy backend.
 */

#include <asm/elf.h>

#define ELF_EM_AARCH64       183U

int elf_machine_supported(uint16_t machine)
{
	return machine == ELF_EM_AARCH64;
}
