/* SPDX-License-Identifier: GPL-3.0-only */
/**
 * IR0 Kernel — Core system software
 * Copyright (C) 2026  Iván Rodriguez
 *
 * This file is part of the IR0 Operating System.
 * Distributed under the terms of the GNU General Public License v3.0.
 * See the LICENSE file in the project root for full license information.
 *
 * File: test_lock_order.c
 * Description: The lock-order checker enforces D8; no path violates it (kernel.ktest).
 */

#include <tests/ktest/ktest_harness.h>
#include <ir0/process.h>
#include <ir0/ipc.h>
#include <ir0/pmm.h>
#include <ir0/sock_icmp.h>
#include <ir0/spinlock.h>
#include <config.h>
#include <string.h>

/*
 * The lock-order checker (CONFIG_DEBUG_LOCK_ORDER, on in the default and
 * test builds) reports a D8 violation once and turns itself off; the
 * runners fail on the report. Each case announces the one violation it
 * causes in ir0_spin_expected_violations, so the checker only counts it:
 * the counter moving and the announcement being consumed prove the path
 * that reports otherwise was taken, and the checker stays on.
 */
static ir0_spinlock_t ktest_outer = IR0_SPINLOCK_INIT(IR0_LOCK_SUBSYS);
static ir0_spinlock_t ktest_inner = IR0_SPINLOCK_INIT(IR0_LOCK_HEAP);

static void ktest_expect_one_violation(unsigned long before)
{
	KASSERT_EQ(ir0_spin_violations - before, 1UL);
	KASSERT_EQ(ir0_spin_expected_violations, 0U);
	ir0_spin_expected_violations = 0;
}

void ktest_lock_order_reverse_panics(void)
{
	unsigned long before;
	unsigned long outer;
	unsigned long inner;

	KTEST_BEGIN("lock_order_reverse_panics");
	KASSERT_EQ(DEBUG_LOCK_ORDER, 1);
	KASSERT_EQ(ir0_spin_held(), 0U);

	/* The order itself: outer then inner is legal. */
	before = ir0_spin_violations;
	outer = ir0_spin_lock_irqsave(&ktest_outer);
	inner = ir0_spin_lock_irqsave(&ktest_inner);
	KASSERT_EQ(ir0_spin_held(), 2U);
	ir0_spin_unlock_irqrestore(&ktest_inner, inner);
	ir0_spin_unlock_irqrestore(&ktest_outer, outer);
	KASSERT_EQ(ir0_spin_violations - before, 0UL);

	/* Reverse order: a lower level under a deeper one. */
	before = ir0_spin_violations;
	ir0_spin_expected_violations = 1;
	inner = ir0_spin_lock_irqsave(&ktest_inner);
	outer = ir0_spin_lock_irqsave(&ktest_outer);
	ir0_spin_unlock_irqrestore(&ktest_outer, outer);
	ir0_spin_unlock_irqrestore(&ktest_inner, inner);
	ktest_expect_one_violation(before);

	/*
	 * A holder taking its own lock again (equal level). Only the checker
	 * sees the second acquisition: with the SMP ticket lock a real one
	 * spins forever on itself, as in Linux once lockdep has reported.
	 */
	before = ir0_spin_violations;
	ir0_spin_expected_violations = 1;
	outer = ir0_spin_lock_irqsave(&ktest_outer);
	ir0_lock_acquire(&ktest_outer);
	ir0_lock_release(&ktest_outer);
	ir0_spin_unlock_irqrestore(&ktest_outer, outer);
	ktest_expect_one_violation(before);

	/* The process registry (level 1) under a subsystem lock. */
	before = ir0_spin_violations;
	ir0_spin_expected_violations = 1;
	outer = ir0_spin_lock_irqsave(&ktest_outer);
	(void)process_find_by_pid(1);
	ir0_spin_unlock_irqrestore(&ktest_outer, outer);
	ktest_expect_one_violation(before);

	/* A spinlock held across a context switch. */
	before = ir0_spin_violations;
	ir0_spin_expected_violations = 1;
	outer = ir0_spin_lock_irqsave(&ktest_outer);
	ir0_spin_assert_none_held();
	ir0_spin_unlock_irqrestore(&ktest_outer, outer);
	ktest_expect_one_violation(before);

	KASSERT_EQ(ir0_spin_held(), 0U);
	KTEST_END();
}

void ktest_ipc_purge_takes_ipc_lock_once(void)
{
	ipc_channel_t *channel;
	process_t exiting;
	unsigned long before;
	uint32_t id = 0x4b544c4fu; /* "KTLO" */

	KTEST_BEGIN("ipc_purge_takes_ipc_lock_once");
	memset(&exiting, 0, sizeof(exiting));
	channel = ipc_channel_get_or_create(id);
	KASSERT(channel != NULL);
	if (!channel)
	{
		KTEST_END();
		return;
	}
	ipc_channel_ref(channel);
	wait_queue_add(&channel->read_queue, &exiting);
	before = ir0_spin_violations;
	ipc_purge_waiters_for_process(&exiting);
	KASSERT_EQ(ir0_spin_violations - before, 0UL);
	KASSERT(channel->read_queue.head == NULL);
	KASSERT(channel->read_queue.tail == NULL);
	ipc_channel_unref(channel);
	KTEST_END();
}

void ktest_sock_icmp_release_takes_lock_once(void)
{
	struct sock_icmp *sock;
	unsigned long before;

	KTEST_BEGIN("sock_icmp_release_takes_lock_once");
	sock = sock_icmp_create();
	KASSERT(sock != NULL);
	if (!sock)
	{
		KTEST_END();
		return;
	}
	before = ir0_spin_violations;
	sock_icmp_release(sock);
	KASSERT_EQ(ir0_spin_violations - before, 0UL);
	KTEST_END();
}

void ktest_pmm_owner_audit_respects_lock_order(void)
{
	uintptr_t frame;
	uint64_t orphan = 0;
	uint64_t double_free = 0;
	uint64_t missing = 0;
	unsigned long before;

	KTEST_BEGIN("pmm_owner_audit_respects_lock_order");
	KASSERT(process_get_current() != NULL);
	frame = pmm_alloc_frame();
	KASSERT(frame != 0);
	if (!frame || !process_get_current())
	{
		if (frame)
			pmm_free_frame(frame);
		KTEST_END();
		return;
	}
	/* A live user owner makes the audit look the pid up. */
	pmm_frame_set_owner_class(frame, PMM_OWNER_USER,
				  (int32_t)process_pid(process_get_current()));
	before = ir0_spin_violations;
	pmm_owner_audit(&orphan, &double_free, &missing);
	KASSERT_EQ(ir0_spin_violations - before, 0UL);
	pmm_frame_set_owner_class(frame, PMM_OWNER_KERNEL, 0);
	pmm_free_frame(frame);
	KTEST_END();
}
