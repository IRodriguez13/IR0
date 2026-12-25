/* SPDX-License-Identifier: GPL-3.0-only */
/*
 * The page of clock data the kernel shares with the vDSO ([vvar], Linux
 * struct vdso_data). Built into the kernel and into the vDSO: freestanding.
 */

#pragma once

#include <stdint.h>

/* No counter user code can read: the vDSO makes the system call. */
#define VDSO_CLOCKMODE_NONE	0

/*
 * Written by the kernel under @seq, odd while it writes. CLOCK_MONOTONIC is
 * @base_ns plus ((counter - @cycle_last) * @mult) >> 32; CLOCK_REALTIME adds
 * @real_offset_ns. The coarse clocks read @coarse_ns, set every tick.
 */
struct vdso_data
{
	uint32_t seq;
	uint32_t clock_mode;
	uint64_t cycle_last;
	uint64_t mult;
	uint64_t base_ns;
	uint64_t coarse_ns;
	int64_t real_offset_ns;
};
