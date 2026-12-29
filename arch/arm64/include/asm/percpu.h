/* SPDX-License-Identifier: GPL-3.0-only */
/**
 * IR0 Kernel — Core system software
 * Copyright (C) 2026  Iván Rodriguez
 *
 * File: percpu.h
 * Description: The area of this CPU, by the register that keeps it.
 */

#pragma once

struct ir0_cpu_local;

static inline struct ir0_cpu_local *cpu_local(void)
{
	struct ir0_cpu_local *cpu;

	__asm__ volatile("mrs %0, tpidr_el1" : "=r"(cpu));
	return cpu;
}
