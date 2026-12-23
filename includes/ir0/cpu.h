/**
 * IR0 Kernel — Core system software
 * Copyright (C) 2026  Iván Rodriguez
 *
 * This file is part of the IR0 Operating System.
 * Distributed under the terms of the GNU General Public License v3.0.
 * See the LICENSE file in the project root for full license information.
 *
 * File: cpu.h
 * Description: Simple polymorphic CPU/ISA facades (build selects impl).
 */

/* SPDX-License-Identifier: GPL-3.0-only */

#pragma once

#include <stddef.h>
#include <stdint.h>

/*
 * Portable names — no arch_ prefix. ISA asm lives in arch backends.
 * Prefer these over legacy arch_* from new/portable call sites.
 */

void smp_mb(void);

/*
 * mb() orders and completes all prior memory and device accesses system-wide.
 * cpu_sync() makes later instructions observe the effects of prior ones
 * (needed after interrupt-controller programming on arm64).
 */
void mb(void);
void cpu_sync(void);

void enable_interrupts(void);
void disable_interrupts(void);

/*
 * Save IRQ state and disable IRQs; restore with irq_restore().
 * Portable critical sections (spinlock, pipe refcount, …).
 */
unsigned long irq_save(void);
void irq_restore(unsigned long flags);

/*
 * cpu_sleep(): stop this CPU until the next interrupt (the ISA wait insn);
 * one job, no IRQ change. Only the idle backends, panic's final stop and
 * machine_halt() call it (arch-guard); anything else that waits sleeps on
 * a wait queue.
 *
 * cpu_idle(): called with IRQs masked after the last "anything to run?"
 * check; sleeps until an interrupt and returns with IRQs enabled, without
 * losing a wakeup that arrives in between (Linux arch_cpu_idle()).
 */
void cpu_sleep(void);
void cpu_idle(void);

/*
 * Logical CPU topology.  UP builds expose the boot CPU through the same
 * contract that scheduler/IRQ code will consume once SMP is enabled.
 * Masks use logical CPU ids; firmware and hardware ids stay arch-private.
 */
unsigned int cpu_id(void);
uint64_t cpu_possible_mask(void);
uint64_t cpu_present_mask(void);
uint64_t cpu_online_mask(void);
uint64_t cpu_active_mask(void);
unsigned int cpu_online_count(void);
int cpu_is_possible(unsigned int cpu);
int cpu_is_present(unsigned int cpu);
int cpu_is_online(unsigned int cpu);
int cpu_is_active(unsigned int cpu);
/* Linux set_cpu_possible/present(cpu, true) and set_cpu_online(). */
void set_cpu_possible(unsigned int cpu);
void set_cpu_present(unsigned int cpu);
void set_cpu_online(unsigned int cpu, int online);

/* @mask as a Linux cpulist line, "0-3,6\n": its length or -errno. */
int cpumap_print_list(char *buf, size_t size, uint64_t mask);

uint64_t timer_read(void);

/*
 * A word from the CPU's random number instruction (Linux
 * arch_get_random_seed_longs()): 1, or 0 when there is none or it has
 * nothing to give now.
 */
int cpu_random_seed(uint64_t *word);


