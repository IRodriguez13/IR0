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

/* The one CPU: a signal handler of this thread is all that runs beside it. */
static volatile int irqs_on;
static volatile int tick_pending;

/* The timer, as the ISAs take it: with interrupts off, on @frame. */
static void timer_tick(void *frame)
{
	void *prev_frame;

	tick_pending = 0;
	cpu_local_irq_enter();
	prev_frame = cpu_local_set_irq_frame(frame);
	tick_handle_periodic();
	(void)cpu_local_set_irq_frame(prev_frame);
	(void)cpu_local_irq_leave();
}

/* With interrupts on: the kernel was interrupted, it has no frame. */
static void run_timer(void)
{
	irqs_on = 0;
	barrier();
	timer_tick(NULL);
	barrier();
	irqs_on = 1;
}

/* With them off, a guest that runs stops for the timer. */
void hosted_timer_signal(void)
{
	tick_pending = 1;
	if (!irqs_on)
		host_guest_interrupt();
	while (irqs_on && tick_pending)
		run_timer();
}

const volatile int *hosted_timer_pending(void)
{
	return &tick_pending;
}

/* Interrupts are off; the exit to user mode may schedule. */
void hosted_irq_from_user(void *frame)
{
	if (tick_pending)
		timer_tick(frame);
	irqentry_exit_to_user_mode(frame);
}

void enable_interrupts(void)
{
	barrier();
	irqs_on = 1;
	barrier();
	while (irqs_on && tick_pending)
		run_timer();
}

void disable_interrupts(void)
{
	irqs_on = 0;
	barrier();
}

unsigned long irq_save(void)
{
	unsigned long flags = (unsigned long)irqs_on;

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

/* Asleep with interrupts off nothing wakes a CPU: the program is over. */
void cpu_sleep(void)
{
	if (!irqs_on)
		host_exit(HOSTED_EXIT_STOPPED);
	host_wait_signal(&tick_pending);
}

void cpu_idle(void)
{
	host_wait_signal(&tick_pending);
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
