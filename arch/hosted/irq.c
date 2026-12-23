/* SPDX-License-Identifier: GPL-3.0-only */
/**
 * IR0 Kernel - Hosted: interrupts
 *
 * Copyright (C) 2026 Iván Rodriguez
 *
 * File: irq.c
 * Description: Interrupts are signals of the host. Masking them is a flag, not a
 *              system call: one that comes while they are off waits in
 *              another flag, as User Mode Linux does.
 */

#include <ir0/msi.h>
#include "hosted.h"

#include <config.h>
#include <ir0/atomic.h>
#include <ir0/clock.h>
#include <ir0/cpu.h>
#include <ir0/entry.h>
#include <ir0/errno.h>
#include <ir0/irq.h>
#include <ir0/percpu.h>
#include <ir0/smp.h>
#include <stddef.h>
#include <stdint.h>

/* The exit status of a kernel that stopped for good: a panic. */
#define HOSTED_EXIT_STOPPED 1

/* What an IPI asks a CPU, bits of struct hosted_cpu.ipi. */
#define HOSTED_IPI_RESCHEDULE 1
#define HOSTED_IPI_CALL_FUNCTION 2

/*
 * One CPU, the state its thread's signal handlers share with it. Only the
 * thread of the CPU writes irqs_on and tick; any CPU may add to ipi. @any is
 * set with each of them: the guest and an idle CPU wait on it.
 *
 * A task may stop on one CPU and go on on another, in the middle of a
 * function: each access finds the CPU again (this_hcpu()), none keeps it
 * across what may switch tasks.
 */
struct hosted_cpu
{
	volatile int irqs_on;
	volatile int tick;
	volatile int ipi;
	volatile int any;
};

static struct hosted_cpu hcpu[NR_CPUS];

static struct hosted_cpu *this_hcpu(void)
{
	return &hcpu[host_cpu_self()];
}

/* The timer, as the ISAs take it: with interrupts off, on @frame. */
static void timer_tick(void *frame)
{
	void *prev_frame;

	cpu_local_irq_enter();
	prev_frame = cpu_local_set_irq_frame(frame);
	tick_handle_periodic();
	(void)cpu_local_set_irq_frame(prev_frame);
	(void)cpu_local_irq_leave();
}

/* The IPIs of @bits, as the ISAs' vectors run them. */
static void ipi_run(int bits)
{
	cpu_local_irq_enter();
	if (bits & HOSTED_IPI_CALL_FUNCTION)
		generic_smp_call_function_interrupt();
	if (bits & HOSTED_IPI_RESCHEDULE)
		scheduler_ipi();
	(void)cpu_local_irq_leave();
}

/* Interrupts off: what is pending, on @frame (NULL: the kernel's). */
static void run_pending(void *frame)
{
	struct hosted_cpu *c = this_hcpu();
	int bits;

	c->any = 0;
	barrier();
	bits = __atomic_exchange_n(&c->ipi, 0, __ATOMIC_ACQ_REL);
	if (bits)
		ipi_run(bits);
	c = this_hcpu();
	if (c->tick)
	{
		c->tick = 0;
		timer_tick(frame);
	}
}

/* With interrupts on: the kernel was interrupted, it has no frame. */
static void run_interrupts(void)
{
	while (this_hcpu()->irqs_on && this_hcpu()->any)
	{
		this_hcpu()->irqs_on = 0;
		barrier();
		run_pending(NULL);
		barrier();
		this_hcpu()->irqs_on = 1;
	}
}

/* A signal of this CPU's thread: with interrupts off it waits. */
static void interrupt_signal(void)
{
	if (!this_hcpu()->irqs_on)
		host_guest_interrupt();
	run_interrupts();
}

void hosted_timer_signal(void)
{
	this_hcpu()->tick = 1;
	this_hcpu()->any = 1;
	interrupt_signal();
}

void hosted_ipi_signal(void)
{
	interrupt_signal();
}

/* From any CPU: @bits for @cpu, and its thread hears of it. */
static void ipi_send(unsigned int cpu, int bits)
{
	struct hosted_cpu *c = &hcpu[cpu];

	__atomic_fetch_or(&c->ipi, bits, __ATOMIC_ACQ_REL);
	/*
	 * Only the sender that finds nothing pending signals the thread: it
	 * clears @any before it takes the bits, so later bits find it clear.
	 * A signal for each IPI nests handlers faster than they return.
	 */
	if (!__atomic_exchange_n(&c->any, 1, __ATOMIC_ACQ_REL))
		host_cpu_kick(cpu);
}

void send_reschedule_ipi(unsigned int cpu)
{
	ipi_send(cpu, HOSTED_IPI_RESCHEDULE);
}

void send_call_function_ipi_mask(uint64_t mask)
{
	unsigned int cpu;

	for (cpu = 0; cpu < NR_CPUS; cpu++)
	{
		if (mask & ((uint64_t)1 << cpu))
			ipi_send(cpu, HOSTED_IPI_CALL_FUNCTION);
	}
}

const volatile int *hosted_timer_pending(void)
{
	return &this_hcpu()->any;
}

/* Interrupts are off; the exit to user mode may schedule. */
void hosted_irq_from_user(void *frame)
{
	if (this_hcpu()->any)
		run_pending(frame);
	irqentry_exit_to_user_mode(frame);
}

void enable_interrupts(void)
{
	barrier();
	this_hcpu()->irqs_on = 1;
	barrier();
	run_interrupts();
}

void disable_interrupts(void)
{
	this_hcpu()->irqs_on = 0;
	barrier();
}

unsigned long irq_save(void)
{
	unsigned long flags = (unsigned long)this_hcpu()->irqs_on;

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

/*
 * Asleep with interrupts off nothing wakes a CPU. One that smp_send_stop()
 * took offline waits for the end; the one that stops the machine ends the
 * program.
 */
void cpu_sleep(void)
{
	if (!this_hcpu()->irqs_on)
	{
		if (!cpu_is_online(host_cpu_self()))
			host_cpu_park();
		host_exit(HOSTED_EXIT_STOPPED);
	}
	host_wait_signal(&this_hcpu()->any);
}

void cpu_idle(void)
{
	host_wait_signal(&this_hcpu()->any);
	enable_interrupts();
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

/* No device interrupts yet: the timer does not go through the lines. */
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
	return "signal";
}

int irq_show_cpu_rows(char *buf, size_t count)
{
	return irq_show_cpu_row(buf, count, "LOC",
				offsetof(struct ir0_cpu_local, local_timer_ticks),
				"Local timer interrupts");
}

/* No device raises its own interrupts on hosted. */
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
