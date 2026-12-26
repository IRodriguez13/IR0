/**
 * IR0 Kernel — Core system software
 * Copyright (C) 2026  Iván Rodriguez
 *
 * This file is part of the IR0 Operating System.
 * Distributed under the terms of the GNU General Public License v3.0.
 * See the LICENSE file in the project root for full license information.
 *
 * File: exc_early.h
 * Description: C handlers of the arm64 exception vector table.
 */

/* SPDX-License-Identifier: GPL-3.0-only */

#pragma once

#include <stdint.h>

/* Install ir0_el1_vectors into VBAR_EL1. Returns 0 or -EINVAL. */
int arm64_vbar_early_install(void);

/*
 * C handlers of the vector table (vectors.S). @frame is the saved state
 * (asm/exc_frame.h): x0..x30, then SP_EL0, ELR_EL1, SPSR_EL1.
 */
void arm64_exc_sync_el1(uint64_t *frame);
void arm64_exc_sync_lower(uint64_t *frame);
void arm64_exc_irq_el1(uint64_t *frame);

/* TPIDR_EL0, which EL0 writes at will, to the current task. */
void arm64_save_user_tls(void);
/* An abort, of EL0 with its @frame or of the kernel with none: common MM. */
void arm64_abort_to_common_mm(uint64_t esr, uint64_t *frame);

/* An entry IR0 does not handle; @vector is its table index. Panics. */
void arm64_exc_bad_mode(uint64_t *frame, unsigned int vector)
	__attribute__((noreturn));
