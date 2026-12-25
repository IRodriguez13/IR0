/**
 * IR0 Kernel — Core system software
 * Copyright (C) 2026  Iván Rodriguez
 *
 * This file is part of the IR0 Operating System.
 * Distributed under the terms of the GNU General Public License v3.0.
 * See the LICENSE file in the project root for full license information.
 *
 * File: tsc.c
 * Description: x86-64 time hardware: the TSC clocksource and time_init()
 */

/* SPDX-License-Identifier: GPL-3.0-only */

#include <stdint.h>
#include <config.h>
#include <asm/io.h>
#include <drivers/timer/pit/pit.h>
#include <asm/apic.h>
#include <asm/processor.h>
#include <asm/vdso_contract.h>
#include <ir0/delay.h>
#include <ir0/cpu.h>
#include <ir0/ktm/klog.h>
#include <ir0/timekeeping.h>

/* PC port B (i8255 port 0x61): PIT channel 2 gate in, OUT2 back. */
#define PORT_B			0x61
#define PORT_B_GATE2		0x01
#define PORT_B_SPEAKER		0x02
#define PORT_B_OUT2		0x20
#define PIT_REG_CHAN2		0x42
/* Channel 2, lobyte/hibyte, mode 0 (interrupt on terminal count). */
#define PIT_CMD_CHAN2_ONESHOT	0xB0

#define TSC_CALIBRATE_MS	20
/* Spins of OUT2 polling before the PIT is taken as absent. */
#define TSC_CALIBRATE_SPINS	50000000UL

uint64_t tsc_khz;

uint64_t timer_read(void)
{
	uint32_t lo, hi;

	__asm__ volatile("rdtsc" : "=a"(lo), "=d"(hi));
	return ((uint64_t)hi << 32) | lo;
}

/*
 * Linux pit_calibrate_tsc(): count TSC cycles while PIT channel 2 counts
 * TSC_CALIBRATE_MS down from its gate opening to terminal count, which
 * raises OUT2. Returns cycles per second, or 0 when OUT2 never rose.
 */
static uint64_t pit_calibrate_tsc(void)
{
	uint32_t latch = PIT_BASE_FREC * TSC_CALIBRATE_MS / 1000;
	unsigned long flags = irq_save();
	unsigned long spins = 0;
	uint8_t port_b = inb(PORT_B);
	uint64_t start;
	uint64_t end;

	outb(PORT_B, (uint8_t)((port_b & ~PORT_B_SPEAKER) & ~PORT_B_GATE2));
	outb(PIT_REG_COMMAND, PIT_CMD_CHAN2_ONESHOT);
	outb(PIT_REG_CHAN2, (uint8_t)(latch & 0xFF));
	outb(PIT_REG_CHAN2, (uint8_t)(latch >> 8));
	outb(PORT_B, (uint8_t)((port_b & ~PORT_B_SPEAKER) | PORT_B_GATE2));
	start = timer_read();
	while (!(inb(PORT_B) & PORT_B_OUT2) && ++spins < TSC_CALIBRATE_SPINS)
		;
	end = timer_read();
	outb(PORT_B, port_b);
	irq_restore(flags);
	if (spins >= TSC_CALIBRATE_SPINS)
		return 0;
	return (end - start) * 1000 / TSC_CALIBRATE_MS;
}

static struct clocksource tsc_clocksource = {
	.name = "tsc",
	.read = timer_read,
	.vdso_clock_mode = VDSO_CLOCKMODE_TSC,
};

/*
 * Every x86-64 CPU has a TSC. It is the clocksource once calibrated; on a
 * host whose TSC stops or drifts between CPUs it would not be (Linux checks
 * CPUID invariant TSC and watchdogs it against HPET/ACPI PM), which is a
 * limitation here.
 */
static void tsc_init(void)
{
	uint64_t hz = pit_calibrate_tsc();

	if (hz == 0)
	{
		klog_warn("TSC", "PIT calibration failed; time advances per tick");
		return;
	}
	tsc_khz = hz / 1000;
	clocksource_register_hz(&tsc_clocksource, hz);
	klog_info_fmt("TSC", "%llu.%03llu MHz", (unsigned long long)(tsc_khz / 1000),
		      (unsigned long long)(tsc_khz % 1000));
}

/* Before calibration, one port 0x80 write takes about a microsecond. */
void udelay(unsigned long us)
{
	uint64_t start;
	uint64_t cycles;

	if (tsc_khz == 0)
	{
		while (us--)
			io_wait();
		return;
	}
	cycles = (uint64_t)us * tsc_khz / 1000;
	start = timer_read();
	while (timer_read() - start < cycles)
		__asm__ volatile("pause" ::: "memory");
}

/*
 * Linux setup_boot_APIC_clock(): with the TSC as clocksource the boot CPU
 * ticks on its local APIC timer, as every other CPU does, and the PIT only
 * served to calibrate the TSC. Without a calibrated TSC the APIC timer has
 * nothing to be measured against, and the PIT keeps the tick.
 */
void time_init(void)
{
	tsc_init();
	if (tsc_khz != 0 && apic_timer_calibrate() == 0 &&
	    apic_setup_local_timer() == 0)
	{
		klog_info("TSC", "tick on the local APIC timer");
		return;
	}
	init_PIT(CONFIG_TICK_RATE_HZ);
}
