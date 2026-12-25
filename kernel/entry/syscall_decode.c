/* SPDX-License-Identifier: GPL-3.0-only */
/**
 * IR0 Kernel — Core system software
 * Copyright (C) 2026  Iván Rodriguez
 *
 * This file is part of the IR0 Operating System.
 * Distributed under the terms of the GNU General Public License v3.0.
 * See the LICENSE file in the project root for full license information.
 *
 * File: syscall_decode.c
 * Description: Native Linux syscall number to semantic identity, for every
 *              ISA. The table comes from <ir0/syscall_id.h>: an identity is
 *              decoded wherever the ISA's <asm/unistd.h> exports its number,
 *              so what a program sees there is what the kernel dispatches.
 */

#include <ir0/syscall_id.h>
#include <ir0/syscall_linux.h>

_Static_assert(IR0_SYSCALL_COUNT <= UINT16_MAX, "identities fit the decode table");

/* Indexed by the native number; 0 (IR0_SYSCALL_UNKNOWN) where none. */
static const uint16_t syscall_decode_table[] = {
#include <generated/syscall_decode.h>
};

enum ir0_syscall_id syscall_decode_number(uint64_t abi_number)
{
	if (abi_number >= sizeof(syscall_decode_table) / sizeof(syscall_decode_table[0]))
		return IR0_SYSCALL_UNKNOWN;
	return (enum ir0_syscall_id)syscall_decode_table[abi_number];
}
