/* SPDX-License-Identifier: GPL-3.0-only */
/**
 * IR0 Kernel — Core system software
 * Copyright (C) 2026  Iván Rodriguez
 *
 * This file is part of the IR0 Operating System.
 * Distributed under the terms of the GNU General Public License v3.0.
 * See the LICENSE file in the project root for full license information.
 *
 * File: regset.c
 * Description: What the register tables of every ISA share.
 */

#include <ir0/regset.h>
#include <ir0/fpu_backend.h>
#include <ir0/kmem.h>
#include <ir0/process.h>
#include <ir0/signal_irq.h>
#include <ir0/signals.h>

const struct user_regset *
user_regset_find(const struct user_regset_view *view, uint32_t type)
{
	unsigned int i;

	for (i = 0; i < view->n; i++)
	{
		if (view->regsets[i].note_type == type)
			return &view->regsets[i];
	}
	return NULL;
}

struct sigcontext *regset_context(struct process *t)
{
	struct sigcontext *ctx = kmalloc(sizeof(*ctx));

	if (!ctx)
		return NULL;
	signal_fill_sigcontext_from_syscall_frame(
		ctx, &t->syscall_frame, syscall_frame_return(&t->syscall_frame));
	/* That took the FP registers of the running task. */
	fpu_save_sigcontext(&t->task, ctx);
	return ctx;
}
