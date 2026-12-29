/* SPDX-License-Identifier: GPL-3.0-only */
/**
 * IR0 Kernel — Core system software
 * Copyright (C) 2026  Iván Rodriguez
 *
 * This file is part of the IR0 Operating System.
 * Distributed under the terms of the GNU General Public License v3.0.
 * See the LICENSE file in the project root for full license information.
 *
 * File: regset.h
 * Description: The registers of a task that ptrace(2) and the core dumps show
 *              (Linux <linux/regset.h>): one table per ISA and ABI.
 */

#pragma once

#include <ir0/compat.h>
#include <stddef.h>
#include <stdint.h>

struct process;
struct sigcontext;

/* Room for the largest image of any ISA: the XSAVE one. */
#define USER_REGSET_MAX 1024

struct user_regset
{
	const char *note_name;	/* NN_*, the owner of its note */
	uint32_t note_type;	/* NT_* */
	uint32_t size;		/* a transfer of ptrace(2) is a multiple of it */
	/*
	 * The image of @t, that is current or does not run, to @to. Its bytes;
	 * -ENODEV when this CPU or this task has no such registers.
	 */
	int (*get)(struct process *t, void *to);
	/*
	 * The reverse, of as many bytes; @t does not run. Refused, with nothing
	 * changed, when it holds what a program may not have. NULL: read only.
	 */
	int (*set)(struct process *t, const void *from);
};

/* The first one is the general registers, NT_PRSTATUS. */
struct user_regset_view
{
	const struct user_regset *regsets;
	unsigned int n;
	uint16_t machine;	/* EM_*, of its core dumps */
};

const struct user_regset_view *native_regset_view(void);

/* The view of the 32-bit ABI if @compat, the native one if not. */
static inline const struct user_regset_view *user_regset_view(int compat)
{
	return compat ? compat_regset_view() : native_regset_view();
}

/* The one with @type, or NULL. */
const struct user_regset *
user_regset_find(const struct user_regset_view *view, uint32_t type);

/*
 * The user state of @t, that is current or does not run, FP registers
 * included. For the ISA's get() and set(). kfree() it; NULL without memory.
 */
struct sigcontext *regset_context(struct process *t);
