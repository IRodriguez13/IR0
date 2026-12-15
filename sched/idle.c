/**
 * IR0 Kernel — Core system software
 * Copyright (C) 2026  Iván Rodriguez
 *
 * This file is part of the IR0 Operating System.
 * Distributed under the terms of the GNU General Public License v3.0.
 * See the LICENSE file in the project root for full license information.
 *
 * File: idle.c
 * Description: The idle task: poll interrupt-less devices, run woken tasks,
 *              halt until the next interrupt.
 */

/* SPDX-License-Identifier: GPL-3.0-only */

#include <ir0/cpu.h>
#include <ir0/smp.h>
#include <ir0/idle.h>
#include <ir0/sched.h>
#include <ir0/smp_lock.h>

#define KERNEL_IDLE_POLLS 8

/*
 * Polls for devices that may not raise an interrupt. Each owner registers
 * its own function from its init. A missing owner never registers, so the
 * idle task does not call a no-op. Sleeping tasks never run this list:
 * they wait in schedule() for a wake.
 */

static void (*idle_polls[KERNEL_IDLE_POLLS])(void);
static int idle_poll_count;

void kernel_idle_poll_register(void (*poll)(void))
{
	int i;

	if (!poll)
		return;

	for (i = 0; i < idle_poll_count; i++)
	{
		if (idle_polls[i] == poll)
			return;
	}

	if (idle_poll_count >= KERNEL_IDLE_POLLS)
		return;

	idle_polls[idle_poll_count] = poll;
	idle_poll_count++;
}

/*
 * The boot CPU polls: one poller is enough for a device, and the others would
 * only queue for the big lock.
 */
static void run_idle_polls(void)
{
	int i;

	if (cpu_id() != 0 || idle_poll_count == 0)
		return;
	lock_kernel();
	for (i = 0; i < idle_poll_count; i++)
		idle_polls[i]();
	unlock_kernel();
}

/* Every CPU's idle task (Linux do_idle()). It holds no big lock. */
void kernel_idle_loop(void)
{
	for (;;)
	{
		enable_interrupts();
		unlock_kernel();
		run_idle_polls();
		/*
		 * Check with IRQs masked, then cpu_idle() sleeps and unmasks them
		 * in one step, so a wakeup that lands after the check wakes the
		 * sleep instead of waiting for the next tick. The idle task is
		 * never queued: any queued task can run. The tick brings an idle
		 * CPU back here, to look again for a task that waits elsewhere.
		 */
		disable_interrupts();
		if (sched_count_runnable() > 0 || sched_pull_task())
		{
			enable_interrupts();
			schedule();
		}
		else
		{
			cpu_idle();
		}
	}
}
