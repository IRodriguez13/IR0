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

/* The area starts with its own address, so one GS-relative load finds it. */
static inline struct ir0_cpu_local *cpu_local(void)
{
	struct ir0_cpu_local *cpu;

	__asm__ volatile("mov %%gs:0, %0" : "=r"(cpu));
	return cpu;
}
