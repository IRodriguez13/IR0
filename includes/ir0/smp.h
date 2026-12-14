/* SPDX-License-Identifier: GPL-3.0-only */
#pragma once

/*
 * Secondary CPU bring-up (smp-scheduler-design.md D7, stage S2), Linux
 * kernel/cpu.c and kernel/smpboot.c. The generic side lives in smp/; the
 * ISA side in arch/<isa>/sources/smpboot.c provides the hooks below.
 *
 * Boot CPU: smp_init() asks the ISA to enumerate CPUs, then for each
 * present AP: fork_idle(cpu), __cpu_up(cpu, idle), wait for the AP to mark
 * itself online. AP: the ISA entry sets up the CPU and calls
 * secondary_start_kernel(), which installs the idle task as current,
 * starts the local timer, marks the CPU online and idles. Until the big
 * lock (S3) APs run no tasks and take no locks but their own.
 */

#include <stdint.h>

struct process;

/*
 * Boot CPU, interrupts on, clock running: record the boot CPU's
 * identification (also on UP), then bring every present AP up.
 */
void smp_init(void);

/* AP, its per-CPU area installed: never returns. */
void secondary_start_kernel(void) __attribute__((noreturn));

/* AP local timer interrupt: count the tick on this CPU. */
void smp_local_timer_tick(void);

/*
 * ISA hooks. smp_prepare_cpus() marks the CPUs the firmware describes
 * possible and present (set_cpu_possible/present in <ir0/cpu.h>);
 * __cpu_up() starts @cpu on @idle's kernel stack and returns 0 once the
 * start request is sent; cpu_local_timer_init() runs on the AP and starts
 * its own periodic timer.
 */
void smp_prepare_cpus(void);
int __cpu_up(unsigned int cpu, struct process *idle);
void cpu_local_timer_init(void);
