/**
 * IR0 Kernel — Core system software
 * Copyright (C) 2026  Iván Rodriguez
 *
 * File: debugreg.h
 * Description: x86 debug registers DR0-DR7.
 */

/* SPDX-License-Identifier: GPL-3.0-only */

#pragma once

#include <stdint.h>

/* DR6: bits that read as one when nothing happened (Linux DR6_RESERVED). */
#define DR6_RESERVED 0xffff0ff0ULL
/* DR6: a single step. */
#define DR_STEP (1ULL << 14)

/* 0 where they are not the kernel's to use. */
int cpu_has_debug_registers(void);
void debug_reg_write(unsigned int regno, uint64_t value);
uint64_t debug_reg_read(unsigned int regno);
