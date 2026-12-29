/* SPDX-License-Identifier: GPL-3.0-only */
/**
 * IR0 Kernel — Core system software
 * Copyright (C) 2026  Iván Rodriguez
 *
 * File: percpu.h
 * Description: cpu_local() of an ISA without a register for it.
 */

#pragma once

struct ir0_cpu_local;

struct ir0_cpu_local *cpu_local(void);
