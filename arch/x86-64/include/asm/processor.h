/**
 * IR0 Kernel — Core system software
 * Copyright (C) 2026  Iván Rodriguez
 *
 * File: processor.h
 * Description: x86 CPU identification.
 */

/* SPDX-License-Identifier: GPL-3.0-only */

#pragma once

#include <stdint.h>
#include <asm-generic/processor.h>

void cpuid(uint32_t leaf, uint32_t *eax, uint32_t *ebx, uint32_t *ecx,
	   uint32_t *edx);

/* CPUID @leaf, sub-leaf @subleaf (ECX). */
static inline void cpuid_count(uint32_t leaf, uint32_t subleaf, uint32_t *eax, uint32_t *ebx,
			       uint32_t *ecx, uint32_t *edx)
{
	__asm__ volatile("cpuid"
			 : "=a"(*eax), "=b"(*ebx), "=c"(*ecx), "=d"(*edx)
			 : "a"(leaf), "c"(subleaf));
}

/* This CPU's place and caches from CPUID (cpu_topology.c), at bring-up. */
void x86_store_cpu_topology(unsigned int cpu, uint32_t apicid);
void x86_store_cacheinfo(unsigned int cpu, uint32_t apicid);
/* The largest cache, KiB: /proc/cpuinfo's "cache size". */
unsigned int x86_cache_size_kb(unsigned int cpu);

/* TSC frequency from calibration; 0 if it failed (tsc.c). */
extern uint64_t tsc_khz;
