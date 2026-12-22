/* SPDX-License-Identifier: GPL-3.0-only */
/**
 * IR0 Kernel — Core system software
 * Copyright (C) 2026  Iván Rodriguez
 *
 * This file is part of the IR0 Operating System.
 * Distributed under the terms of the GNU General Public License v3.0.
 * See the LICENSE file in the project root for full license information.
 *
 * File: fpu_xstate.h
 * Description: The XSAVE components an x86-64 FPU backend (fpu.c, or the
 *              hosted one) gives programs, and the Linux marks of an XSAVE
 *              image in a signal frame.
 */

#pragma once

#include <stdint.h>
#include <string.h>
#include <asm/sigcontext.h>

/* XCR0 bit of the AVX state (the upper halves of ymm0..ymm15). */
#define FPU_XFEATURE_YMM 0x4ULL
/* Linux FP_XSTATE_MAGIC1/2 and where struct _fpx_sw_bytes sits. */
#define FPU_XSTATE_MAGIC1 0x46505853U
#define FPU_XSTATE_MAGIC2 0x46505845U
#define FPU_SW_BYTES_OFF 464u

/* struct _fpx_sw_bytes, in the FXSAVE area's software-reserved bytes. */
struct fpu_sw_bytes
{
	uint32_t magic1;
	uint32_t extended_size;
	uint64_t xfeatures;
	uint32_t xstate_size;
	uint32_t padding[7];
};

_Static_assert(sizeof(struct fpu_sw_bytes) == 48, "_fpx_sw_bytes size");

/*
 * The XSAVE components enabled in XCR0 (0: the CPU has no XSAVE and the
 * FP state is the FXSAVE area); *@size gets the bytes of the image.
 */
uint64_t fpu_xstate_features(uint32_t *size);

/*
 * Linux save_xstate_epilog(): mark @fp, saved for a signal frame, as
 * XSAVE state of @size bytes holding @xf, closed by FP_XSTATE_MAGIC2.
 * XRSTOR ignores both places. Nothing to mark without XSAVE.
 */
static inline void fpu_xstate_mark(struct fpu_xstate *fp, uint64_t xf,
				   uint32_t size)
{
	struct fpu_sw_bytes sw;
	uint32_t magic2 = FPU_XSTATE_MAGIC2;

	if (!xf || size + sizeof(magic2) > sizeof(*fp))
		return;
	memset(&sw, 0, sizeof(sw));
	sw.magic1 = FPU_XSTATE_MAGIC1;
	sw.extended_size = size + (uint32_t)sizeof(magic2);
	sw.xfeatures = xf;
	sw.xstate_size = size;
	memcpy((unsigned char *)fp + FPU_SW_BYTES_OFF, &sw, sizeof(sw));
	memcpy((unsigned char *)fp + size, &magic2, sizeof(magic2));
}

/*
 * Linux check_xstate_in_sigframe(): is @fp, from a signal frame, XSAVE
 * state as this kernel writes it (both magics, its size)?
 */
static inline int fpu_xstate_marked(const struct fpu_xstate *fp, uint64_t xf,
				    uint32_t size)
{
	struct fpu_sw_bytes sw;
	uint32_t magic2 = 0;

	if (!xf || size + sizeof(magic2) > sizeof(*fp))
		return 0;
	memcpy(&sw, (const unsigned char *)fp + FPU_SW_BYTES_OFF, sizeof(sw));
	if (sw.magic1 != FPU_XSTATE_MAGIC1 || sw.xstate_size != size)
		return 0;
	memcpy(&magic2, (const unsigned char *)fp + size, sizeof(magic2));
	return magic2 == FPU_XSTATE_MAGIC2;
}
