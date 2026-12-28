/* SPDX-License-Identifier: GPL-3.0-only */
/*
 * x86-64 segment selectors. The user ones are Linux ABI: programs test CS
 * against 0x33 and 0x23 and jump between the two (Wine, gdb, CRIU), and the
 * order of slots 4 to 6 is what SYSRET computes from IA32_STAR. The kernel
 * ones are IR0's own.
 */

#pragma once

#include <config.h>
#include <stdint.h>

#define GDT_ENTRY_KERNEL_CS		1
#define GDT_ENTRY_KERNEL_DS		2
#define GDT_ENTRY_DEFAULT_USER32_CS	4
#define GDT_ENTRY_DEFAULT_USER_DS	5
#define GDT_ENTRY_DEFAULT_USER_CS	6
#define GDT_ENTRY_TSS			8	/* two slots */
#define GDT_ENTRY_LDT			10	/* two slots */
/* Each thread's own: set_thread_area(2) of the 32-bit ABI. */
#define GDT_ENTRY_TLS_MIN		12
#define GDT_ENTRY_TLS_MAX		14
#define GDT_ENTRY_TLS_ENTRIES		3
#define GDT_ENTRIES			16

#define USER32_CODE_SEL	(GDT_ENTRY_DEFAULT_USER32_CS * 8 + 3)

#define SEGMENT_RPL_MASK	0x3U
#define SEGMENT_TI_MASK		0x4U	/* set: the LDT */

_Static_assert(KERNEL_CODE_SEL == GDT_ENTRY_KERNEL_CS * 8, "kernel CS");
_Static_assert(KERNEL_DATA_SEL == GDT_ENTRY_KERNEL_DS * 8, "kernel DS");
_Static_assert(USER_CODE_SEL == GDT_ENTRY_DEFAULT_USER_CS * 8 + 3, "user CS");
_Static_assert(USER_DATA_SEL == GDT_ENTRY_DEFAULT_USER_DS * 8 + 3, "user DS");

struct task;

/*
 * 1 when a 64-bit frame may return to ring 3 with @sel in SS: a present,
 * writable data segment of ring 3 (Linux force_valid_ss()).
 */
int user_ss_valid(uint16_t sel);
