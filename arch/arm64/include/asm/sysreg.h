/* SPDX-License-Identifier: GPL-3.0-only */

#pragma once

#include <stdint.h>

/* The system register @r by name (Linux read_sysreg(), write_sysreg()). */
#define read_sysreg(r)                                             \
	({                                                         \
		uint64_t __val;                                    \
		__asm__ volatile("mrs %0, " #r : "=r"(__val));     \
		__val;                                             \
	})

#define write_sysreg(v, r) \
	__asm__ volatile("msr " #r ", %0" :: "r"((uint64_t)(v)) : "memory")
