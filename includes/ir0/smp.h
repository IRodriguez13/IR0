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
 * starts the local timer, marks the CPU online and idles.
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

/*
 * Cross-CPU calls (smp/call_function.c, Linux <linux/smp.h>). @func runs on
 * each online CPU of @mask but this one, with IRQs masked, maybe while
 * that CPU waits for another: it takes no locks and does not sleep. With @wait the call returns once every @func has. Not from an
 * interrupt handler, and not with a spinlock held.
 */
typedef void (*smp_call_func_t)(void *info);

void smp_call_function_many(uint64_t mask, smp_call_func_t func, void *info,
			    int wait);
/* Same on one CPU, this one included; -ENXIO when it is offline. */
int smp_call_function_single(unsigned int cpu, smp_call_func_t func,
			     void *info, int wait);
/*
 * Stop every other CPU for good, to halt, power off or panic. Waits a second
 * at most for those that have interrupts masked.
 */
void smp_send_stop(void);
/* Make @cpu pass through its return-from-interrupt path. */
void smp_send_reschedule(unsigned int cpu);
/* Run the calls queued for this CPU; also from loops that spin for a CPU. */
void flush_smp_call_function_queue(void);

/* What the ISA's IPI handlers run. */
void generic_smp_call_function_interrupt(void);
void scheduler_ipi(void);
/* ISA hooks: raise the interrupt, do not wait for it. */
void send_reschedule_ipi(unsigned int cpu);
void send_call_function_ipi_mask(uint64_t mask);
