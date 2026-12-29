/**
 * IR0 Kernel — Core system software
 * Copyright (C) 2026  Iván Rodriguez
 *
 * SPDX-License-Identifier: GPL-3.0-only
 *
 * Product owners for process_exit(), matching Linux do_exit() subsystems.
 */

#include "process_internal.h"
#include <ir0/wait.h>
#include <ir0/copy_user.h>
#include <ir0/futex.h>
#include <ir0/mm_struct.h>
#include <ir0/poll.h>
#include <ir0/process_exit.h>
#include <ir0/signals.h>
#include <ir0/tty.h>

static void product_exit_robust_list(process_t *dying)
{
	process_exit_robust_list(dying);
}

static void product_clear_child_tid(process_t *dying)
{
	int zero = 0;
	int *tidptr;

	if (!dying->set_tid_ptr)
		return;
	tidptr = dying->set_tid_ptr;
	dying->set_tid_ptr = NULL;
	if (dying->mode == USER_MODE)
	{
		if (copy_to_user_mm(process_pgd(dying), (uintptr_t)tidptr,
				    &zero, sizeof(zero)) == 0)
			(void)ir0_futex_wake(dying, tidptr, IR0_FUTEX_SHARED, 1,
					     FUTEX_BITSET_MATCH_ANY);
	}
	else if (copy_to_user(tidptr, &zero, sizeof(zero)) == 0)
	{
		(void)ir0_futex_wake(dying, tidptr, IR0_FUTEX_SHARED, 1,
				     FUTEX_BITSET_MATCH_ANY);
	}
}

void exec_mm_release(process_t *p)
{
	process_exit_robust_list(p);
	/* Linux mm_release(): nobody else is there to see the word. */
	if (mm_users(p->mm) <= 1)
		p->set_tid_ptr = NULL;
	product_clear_child_tid(p);
}

static void product_purge_wait_queues(process_t *dying)
{
	wait_queue_purge_task(dying);
}

static void product_leave_terminal(process_t *dying)
{
	tty_task_exit(dying);
}

static void product_disarm_clock(process_t *dying)
{
	ir0_clock_wait_disarm(dying);
}

void process_exit_bind_product(void)
{
	static const struct process_exit_services ops = {
		.exit_robust_list = product_exit_robust_list,
		.clear_child_tid = product_clear_child_tid,
		.purge_wait_queues = product_purge_wait_queues,
		.leave_terminal = product_leave_terminal,
		.disarm_clock_wait = product_disarm_clock,
	};

	process_exit_bind_services(&ops);
}
