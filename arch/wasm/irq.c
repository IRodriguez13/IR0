/* SPDX-License-Identifier: GPL-3.0-only */
/**
 * IR0 Kernel - WebAssembly: interrupts
 *
 * Copyright (C) 2026 Iván Rodriguez
 *
 * File: irq.c
 * Description: Nothing interrupts a worker: what the host has for a CPU waits in the memory they share, until interrupts go on, the CPU sleeps or its program stops.
 */

#include "wasm.h"

#include <config.h>
#include <ir0/atomic.h>
#include <ir0/clock.h>
#include <ir0/cpu.h>
#include <ir0/errno.h>
#include <ir0/irq.h>
#include <ir0/msi.h>
#include <ir0/percpu.h>
#include <ir0/smp.h>
#include <stddef.h>
#include <stdint.h>

/* The exit status of a kernel that stopped for good: a panic. */
#define WASM_EXIT_STOPPED 1

/* What an IPI asks a CPU, bits of struct wasm_cpu_shared.ipi. */
#define WASM_IPI_RESCHEDULE 1
#define WASM_IPI_CALL_FUNCTION 2

/* One worker, and one of these, for each CPU. */
static struct wasm_cpu wasm_cpus[NR_CPUS];

struct wasm_cpu *this_wasm_cpu(void)
{
	unsigned int cpu = host_cpu_self();

	if (cpu >= NR_CPUS)
		cpu = 0;
	return &wasm_cpus[cpu];
}

struct wasm_sysregs *wasm_sysregs(void)
{
	return &this_wasm_cpu()->sysregs;
}

HOST_EXPORT(ir0_cpu_shared) struct wasm_cpu_shared *ir0_cpu_shared(unsigned int cpu)
{
	return cpu < NR_CPUS ? &wasm_cpus[cpu].shared : NULL;
}

/* The timer, as the machines take it: with interrupts off, on @frame. */
static void timer_tick(void *frame)
{
	void *prev_frame;

	cpu_local_irq_enter();
	prev_frame = cpu_local_set_irq_frame(frame);
	tick_handle_periodic();
	(void)cpu_local_set_irq_frame(prev_frame);
	(void)cpu_local_irq_leave();
}

static void ipi_run(int bits)
{
	cpu_local_irq_enter();
	if (bits & WASM_IPI_CALL_FUNCTION)
		generic_smp_call_function_interrupt();
	if (bits & WASM_IPI_RESCHEDULE)
		scheduler_ipi();
	(void)cpu_local_irq_leave();
}

void wasm_irq_run(void *frame)
{
	struct wasm_cpu_shared *s = &this_wasm_cpu()->shared;
	int bits;

	/* Before what it announces: the host sets them the other way round. */
	__atomic_store_n(&s->any, 0, __ATOMIC_SEQ_CST);
	bits = __atomic_exchange_n(&s->ipi, 0, __ATOMIC_ACQ_REL);
	if (bits)
		ipi_run(bits);
	if (__atomic_exchange_n(&s->tick, 0, __ATOMIC_ACQ_REL))
		timer_tick(frame);
	/* The rings of the host are of the boot CPU: another would steal a key. */
	if (host_cpu_self() == 0)
	{
		wasm_console_poll();
		wasm_input_poll();
	}
}

int wasm_irq_pending(void)
{
	return __atomic_load_n(&this_wasm_cpu()->shared.any, __ATOMIC_ACQUIRE);
}

void enable_interrupts(void)
{
	struct wasm_cpu *c = this_wasm_cpu();

	c->irqs_on = 1;
	while (c->irqs_on && wasm_irq_pending())
	{
		c->irqs_on = 0;
		wasm_irq_run(NULL);
		c->irqs_on = 1;
	}
}

void wasm_irq_poll(void)
{
	if (this_wasm_cpu()->irqs_on && wasm_irq_pending())
		enable_interrupts();
}

void disable_interrupts(void)
{
	this_wasm_cpu()->irqs_on = 0;
}

unsigned long irq_save(void)
{
	unsigned long flags = (unsigned long)this_wasm_cpu()->irqs_on;

	disable_interrupts();
	return flags;
}

void irq_restore(unsigned long flags)
{
	if (flags)
		enable_interrupts();
	else
		disable_interrupts();
}

/* Asleep with interrupts off nothing wakes a CPU: the machine stopped. */
void cpu_sleep(void)
{
	if (!this_wasm_cpu()->irqs_on)
		host_exit(WASM_EXIT_STOPPED);
	host_wait(&this_wasm_cpu()->shared.any);
	enable_interrupts();
}

void cpu_idle(void)
{
	host_wait(&this_wasm_cpu()->shared.any);
	enable_interrupts();
}

static void ipi_send(unsigned int cpu, int bits)
{
	struct wasm_cpu_shared *s = &wasm_cpus[cpu].shared;

	__atomic_fetch_or(&s->ipi, bits, __ATOMIC_ACQ_REL);
	__atomic_store_n(&s->any, 1, __ATOMIC_SEQ_CST);
	(void)__builtin_wasm_memory_atomic_notify(&s->any, 1);
}

void send_reschedule_ipi(unsigned int cpu)
{
	ipi_send(cpu, WASM_IPI_RESCHEDULE);
}

void send_call_function_ipi_mask(uint64_t mask)
{
	unsigned int cpu;

	for (cpu = 0; cpu < NR_CPUS; cpu++)
	{
		if (mask & ((uint64_t)1 << cpu))
			ipi_send(cpu, WASM_IPI_CALL_FUNCTION);
	}
}

void ir0_boot_port_unmask_irqs(void)
{
}

void irq_tables_init(void)
{
}

void irq_controller_init(void)
{
}

/* No device has a line: the timer and the IPIs do not go through them. */
int irq_hw_enable(uint32_t irq)
{
	(void)irq;
	return -EINVAL;
}

void irq_unmask_line(unsigned irq)
{
	(void)irq;
}

const char *irq_chip_name(void)
{
	return "worker";
}

int irq_show_cpu_rows(char *buf, size_t count)
{
	return irq_show_cpu_row(buf, count, "LOC",
				offsetof(struct ir0_cpu_local, local_timer_ticks),
				"Local timer interrupts");
}

int msi_irq_alloc(void)
{
	return -ENODEV;
}

void msi_irq_free(uint32_t irq)
{
	(void)irq;
}

int msi_irq_message(uint32_t irq, uint64_t *address, uint32_t *data)
{
	(void)irq;
	(void)address;
	(void)data;
	return -EINVAL;
}
