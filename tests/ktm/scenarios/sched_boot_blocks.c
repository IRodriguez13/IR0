/**
 * IR0 Kernel — Core system software
 * Copyright (C) 2026  Iván Rodriguez
 *
 * File: sched_boot_blocks.c
 * Description: KTM scenario — the boot code waits for a mutex and goes on.
 */

/* SPDX-License-Identifier: GPL-3.0-only */

#include <ktm_internal.h>
#include <ir0/atomic.h>
#include <ir0/clock.h>
#include <ir0/cpu.h>
#include <ir0/mutex.h>
#include <ir0/process.h>
#include <ir0/sched.h>
#include <ir0/smp.h>
#include "scenarios.h"

#define HOLD_MS 30U
#define START_TRIES 1000U
#define WAIT_LIMIT_MS 2000U

static DEFINE_MUTEX(boot_blocks_lock);
static atomic_t boot_blocks_held;

static void boot_blocks_holder(void)
{
	mutex_lock(&boot_blocks_lock);
	atomic_set(&boot_blocks_held, 1);
	(void)clock_sleep(HOLD_MS);
	mutex_unlock(&boot_blocks_lock);
	process_exit(0);
}

/*
 * A thread, on another CPU if there is one, holds the mutex the boot code
 * wants. The boot code sleeps for it in schedule() and must come back: it
 * once ran on a stack that was no task's, and the CPU left it for good. It
 * comes back soon: a wait that spins keeps the timer interrupt out.
 */
static int scenario_sched_boot_blocks_run(ktm_context_t *ctx)
{
	uint64_t start = clock_get_uptime_milliseconds();
	uint64_t others = cpu_online_mask() & ~(1ULL << cpu_id());
	process_t *holder;
	unsigned int i;
	int status = -1;
	pid_t pid;

	(void)ctx;
	atomic_set(&boot_blocks_held, 0);
	pid = spawn_kernel(boot_blocks_holder, "boot-blocks");
	KTM_REQUIRE(pid > 0);
	holder = process_find_by_pid(pid);
	KTM_REQUIRE(holder != NULL);
	if (others)
		set_cpus_allowed(holder, others);
	for (i = 0; i < START_TRIES && !atomic_read(&boot_blocks_held); i++)
		(void)clock_sleep(1);
	KTM_REQUIRE(atomic_read(&boot_blocks_held) == 1);

	mutex_lock(&boot_blocks_lock);
	mutex_unlock(&boot_blocks_lock);

	KTM_REQUIRE(process_wait(pid, &status, 0, NULL) == pid);
	KTM_REQUIRE(status == 0);
	KTM_REQUIRE(clock_get_uptime_milliseconds() - start < WAIT_LIMIT_MS);
	return KTM_OK;
}

static const ktm_scenario_t scenario_sched_boot_blocks = {
	.name = "sched.boot_blocks",
	.flags = 0,
	.setup = NULL,
	.run = scenario_sched_boot_blocks_run,
	.teardown = NULL,
};

void ktm_scenario_register_sched_boot_blocks(void)
{
	(void)ktm_scenario_register(&scenario_sched_boot_blocks);
}
