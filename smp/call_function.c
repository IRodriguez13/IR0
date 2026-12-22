/* SPDX-License-Identifier: GPL-3.0-only */
/*
 * Cross-CPU calls and the reschedule interrupt (smp-scheduler-design.md
 * D9, stage S4; Linux kernel/smp.c). The ISA sends the interrupts
 * (send_reschedule_ipi(), send_call_function_ipi_mask()).
 *
 * Every (sender, target) pair has one request slot, as Linux's per-CPU
 * cfd_data: the sender claims a free slot, fills it and publishes it; the
 * target runs it and frees it. No lock is taken on either side, so a
 * request can be served from a CPU that is spinning for a lock.
 *
 * A CPU that waits here serves the requests aimed at it while it waits.
 * Otherwise two CPUs calling each other with IRQs masked would wait for ever.
 */

#include <ir0/atomic.h>
#include <ir0/clock.h>
#include <ir0/cpu.h>
#include <ir0/delay.h>
#include <ir0/errno.h>
#include <ir0/percpu.h>
#include <ir0/power_manag.h>
#include <ir0/problems.h>
#include <ir0/smp.h>
#include <ir0/spinlock.h>
#include <ir0/timer.h>
#include <config.h>

enum csd_state
{
	CSD_FREE,
	CSD_CLAIMED,
	CSD_QUEUED,
	CSD_RUNNING,
};

struct call_single_data
{
	atomic_t state;
	smp_call_func_t func;
	void *info;
};

/* How long smp_send_stop() waits (Linux: one second). */
#define STOP_WAIT_STEPS 1000
#define STOP_WAIT_US    1000

/* Every CPU that takes a call from here on stops. */
static atomic_t smp_stopping;

/* [target][sender]: the target only reads its own row. */
static struct call_single_data cfd_data[NR_CPUS][NR_CPUS];

void flush_smp_call_function_queue(void)
{
	struct call_single_data *row = cfd_data[cpu_id()];
	unsigned int src;

	for (src = 0; src < NR_CPUS; src++)
	{
		struct call_single_data *csd = &row[src];

		/* The IPI may land inside this loop: one of the two runs it. */
		if (atomic_read(&csd->state) != CSD_QUEUED ||
		    atomic_cmpxchg(&csd->state, CSD_QUEUED, CSD_RUNNING) != CSD_QUEUED)
			continue;
		csd->func(csd->info);
		atomic_set_release(&csd->state, CSD_FREE);
	}
}

static void csd_lock_wait(struct call_single_data *csd)
{
	(void)atomic_cond_read_acquire(&csd->state,
		VAL == CSD_FREE || (flush_smp_call_function_queue(), 0));
}

void smp_call_function_many(uint64_t mask, smp_call_func_t func, void *info,
			    int wait)
{
	unsigned int self = cpu_id();
	unsigned int cpu;

	mask &= cpu_online_mask() & ~((uint64_t)1 << self);
	if (!mask)
		return;
	/*
	 * A handler would find the slot its own CPU is filling, and a spinlock
	 * held here may be the one the target's interrupt handler waits for.
	 */
	BUG_ON(cpu_local()->irq_depth != 0);
	if (DEBUG_LOCK_ORDER)
		BUG_ON(ir0_spin_held() != 0);
	for (cpu = 0; cpu < NR_CPUS; cpu++)
	{
		struct call_single_data *csd = &cfd_data[cpu][self];

		if (!(mask & ((uint64_t)1 << cpu)))
			continue;
		/* An earlier call that did not wait may still be pending. */
		csd_lock_wait(csd);
		atomic_set(&csd->state, CSD_CLAIMED);
		csd->func = func;
		csd->info = info;
		atomic_set_release(&csd->state, CSD_QUEUED);
	}
	/* The requests are visible before the interrupt that announces them. */
	smp_mb();
	send_call_function_ipi_mask(mask);
	if (!wait)
		return;
	for (cpu = 0; cpu < NR_CPUS; cpu++)
	{
		if (mask & ((uint64_t)1 << cpu))
			csd_lock_wait(&cfd_data[cpu][self]);
	}
}

int smp_call_function_single(unsigned int cpu, smp_call_func_t func,
			     void *info, int wait)
{
	unsigned long flags;

	if (!cpu_is_online(cpu))
		return -ENXIO;
	if (cpu != cpu_id())
	{
		smp_call_function_many((uint64_t)1 << cpu, func, info, wait);
		return 0;
	}
	/* @func runs with IRQs masked on every CPU, this one included. */
	flags = irq_save();
	func(info);
	irq_restore(flags);
	return 0;
}

void smp_send_stop(void)
{
	uint64_t others = ~((uint64_t)1 << cpu_id());
	int i;

	atomic_set(&smp_stopping, 1);
	smp_mb();
	others &= cpu_online_mask();
	if (!others)
		return;
	send_call_function_ipi_mask(others);
	for (i = 0; i < STOP_WAIT_STEPS && (cpu_online_mask() & others); i++)
		udelay(STOP_WAIT_US);
}

void smp_send_reschedule(unsigned int cpu)
{
	if (cpu != cpu_id() && cpu_is_online(cpu))
		send_reschedule_ipi(cpu);
}

void generic_smp_call_function_interrupt(void)
{
	cpu_local()->call_function_ipis++;
	flush_smp_call_function_queue();
	if (atomic_read(&smp_stopping))
	{
		/* Out of the mask first: nobody waits for an answer of this one. */
		set_cpu_online(cpu_id(), 0);
		machine_halt();
	}
}

void scheduler_ipi(void)
{
	cpu_local()->resched_ipis++;
	/* Maybe a timer queued elsewhere for the CPU that runs the queue. */
	tick_timer_queued(timer_next_expiry());
}
