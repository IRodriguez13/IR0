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
 * Description: No lock is taken twice and the D8 order holds (kernel.ktest).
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
 * A real spinlock deadlocks on both events the UP lock counts in
 * ir0_spin_violations: a holder taking its own lock again, and the process
 * registry (level 1, outermost) taken under another lock. Each case runs one
 * operation and expects the counter not to move.
 */
static ir0_spinlock_t ktest_lock;

void ktest_spinlock_counts_violations(void)
{
	unsigned long before;
	unsigned long outer;
	unsigned long inner;

	KTEST_BEGIN("spinlock_counts_violations");
	before = ir0_spin_violations;
	outer = ir0_spin_lock_irqsave(&ktest_lock);
	inner = ir0_spin_lock_irqsave(&ktest_lock);
	ir0_spin_unlock_irqrestore(&ktest_lock, inner);
	(void)process_find_by_pid(1);
	ir0_spin_unlock_irqrestore(&ktest_lock, outer);
	KASSERT_EQ(ir0_spin_violations - before, 2UL);
	KASSERT_EQ(ir0_spin_held, 0U);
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
