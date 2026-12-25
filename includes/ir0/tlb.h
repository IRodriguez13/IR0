/**
 * IR0 Kernel — Core system software
 * Copyright (C) 2026  Iván Rodriguez
 *
 * File: tlb.h
 * Description: Address-space activate + local TLB invalidate (portable MM hooks).
 */

/* SPDX-License-Identifier: GPL-3.0-only */

#pragma once

#include <stdint.h>

void mm_activate(uintptr_t root);
uintptr_t mm_current_root(void);
void tlb_invalidate_page(uintptr_t va);
void tlb_invalidate_all(void);

/*
 * The same on the other CPUs of @cpus, complete on return: by IPI, or by a
 * broadcast that may reach more CPUs than asked (arm64). A CPU that has
 * left @root may skip the page. Callable with IRQs masked, but not with a
 * spinlock held.
 */
void tlb_shootdown_page(uint64_t cpus, uintptr_t root, uintptr_t va);
/* The pages of [@start, @end) as tlb_shootdown_page(), in one request. */
void tlb_shootdown_range(uint64_t cpus, uintptr_t root, uintptr_t start,
			 uintptr_t end);
void tlb_shootdown_all(uint64_t cpus);
