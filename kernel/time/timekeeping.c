/**
 * IR0 Kernel — Core system software
 * Copyright (C) 2026  Iván Rodriguez
 *
 * This file is part of the IR0 Operating System.
 * Distributed under the terms of the GNU General Public License v3.0.
 * See the LICENSE file in the project root for full license information.
 *
 * File: timekeeping.c
 * Description: Nanosecond time from the registered clocksource
 */

/* SPDX-License-Identifier: GPL-3.0-only */

#include <ir0/timekeeping.h>
#include <ir0/abi/vdso_data.h>
#include <ir0/atomic.h>
#include <ir0/seqlock.h>
#include <ir0/spinlock.h>

/*
 * Linux struct timekeeper, reduced: monotonic time is @base_ns plus the
 * counter's progress since @base_cycles, converted in one 128-bit product
 * so nothing accumulates rounding or overflows between ticks. Without a
 * counter the tick advances @base_ns itself. Readers retry on @seq; the
 * writers (the tick, clocksource registration, clock_settime) also take
 * @lock to exclude each other.
 */
static struct
{
	seqcount_t seq;
	struct clocksource *cs;
	uint64_t base_cycles;
	uint64_t base_ns;
	uint64_t coarse_ns;
	int64_t real_offset_ns;
	struct vdso_data *vdata;
} tk = { .seq = SEQCNT_ZERO };

static ir0_spinlock_t tk_lock = IR0_SPINLOCK_INIT(IR0_LOCK_TIMEKEEPING);

static uint64_t cycles_to_ns(const struct clocksource *cs, uint64_t cycles)
{
	__extension__ typedef unsigned __int128 u128;

	return (uint64_t)(((u128)cycles * cs->mult) >> 32);
}

/*
 * Monotonic ns now; caller is inside a read section or holds the writer
 * side. A counter read behind @base_cycles (another CPU's counter a few
 * cycles late) counts as no progress rather than a huge one.
 */
static uint64_t tk_now_ns(void)
{
	struct clocksource *cs = tk.cs;
	uint64_t delta;

	if (!cs)
		return tk.base_ns;
	delta = cs->read() - tk.base_cycles;
	if ((int64_t)delta < 0)
		delta = 0;
	return tk.base_ns + cycles_to_ns(cs, delta);
}

uint64_t ktime_get_ns(void)
{
	unsigned int seq;
	uint64_t ns;

	do
	{
		seq = read_seqcount_begin(&tk.seq);
		ns = tk_now_ns();
	} while (read_seqcount_retry(&tk.seq, seq));
	return ns;
}

uint64_t ktime_get_real_ns(void)
{
	unsigned int seq;
	uint64_t ns;

	do
	{
		seq = read_seqcount_begin(&tk.seq);
		ns = tk_now_ns() + (uint64_t)tk.real_offset_ns;
	} while (read_seqcount_retry(&tk.seq, seq));
	return ns;
}

uint64_t ktime_get_coarse_ns(void)
{
	unsigned int seq;
	uint64_t ns;

	do
	{
		seq = read_seqcount_begin(&tk.seq);
		ns = tk.coarse_ns;
	} while (read_seqcount_retry(&tk.seq, seq));
	return ns;
}

uint64_t ktime_get_coarse_real_ns(void)
{
	unsigned int seq;
	uint64_t ns;

	do
	{
		seq = read_seqcount_begin(&tk.seq);
		ns = tk.coarse_ns + (uint64_t)tk.real_offset_ns;
	} while (read_seqcount_retry(&tk.seq, seq));
	return ns;
}

uint64_t ktime_get_resolution_ns(void)
{
	return tk.cs ? 1 : TICK_NSEC;
}

const char *clocksource_name(void)
{
	return tk.cs ? tk.cs->name : "jiffies";
}

static unsigned long tk_write_begin(void)
{
	unsigned long flags = ir0_spin_lock_irqsave(&tk_lock);

	write_seqcount_begin(&tk.seq);
	return flags;
}

/* Publish the clock to the vDSO under its own count (Linux update_vsyscall()). */
static void tk_update_vdso(void)
{
	volatile uint32_t *seq;

	if (!tk.vdata)
		return;
	seq = &tk.vdata->seq;
	*seq = *seq + 1;
	smp_wmb();
	tk.vdata->clock_mode = tk.cs ? tk.cs->vdso_clock_mode : VDSO_CLOCKMODE_NONE;
	tk.vdata->cycle_last = tk.base_cycles;
	tk.vdata->mult = tk.cs ? tk.cs->mult : 0;
	tk.vdata->base_ns = tk.base_ns;
	tk.vdata->coarse_ns = tk.coarse_ns;
	tk.vdata->real_offset_ns = tk.real_offset_ns;
	smp_wmb();
	*seq = *seq + 1;
}

static void tk_write_end(unsigned long flags)
{
	tk_update_vdso();
	write_seqcount_end(&tk.seq);
	ir0_spin_unlock_irqrestore(&tk_lock, flags);
}

void clocksource_register_hz(struct clocksource *cs, uint64_t hz)
{
	unsigned long flags;
	uint64_t now;

	if (!cs || !cs->read || hz == 0)
		return;
	cs->mult = (uint64_t)((NSEC_PER_SEC << 32) / hz);
	flags = tk_write_begin();
	now = tk_now_ns();
	tk.cs = cs;
	tk.base_cycles = cs->read();
	tk.base_ns = now;
	tk.coarse_ns = now;
	tk_write_end(flags);
}

void timekeeping_set_real_ns(uint64_t ns)
{
	unsigned long flags = tk_write_begin();

	tk.real_offset_ns = (int64_t)(ns - tk_now_ns());
	tk_write_end(flags);
}

void timekeeping_set_vdso_data(struct vdso_data *vd)
{
	unsigned long flags = tk_write_begin();

	tk.vdata = vd;
	tk_write_end(flags);
}

void timekeeping_tick(void)
{
	unsigned long flags = tk_write_begin();

	if (!tk.cs)
		tk.base_ns += TICK_NSEC;
	tk.coarse_ns = tk_now_ns();
	tk_write_end(flags);
}
