/* SPDX-License-Identifier: GPL-3.0-only */
/**
 * IR0 Kernel — Core system software
 * Copyright (C) 2026  Iván Rodriguez
 *
 * This file is part of the IR0 Operating System.
 * Distributed under the terms of the GNU General Public License v3.0.
 * See the LICENSE file in the project root for full license information.
 *
 * File: capability.h
 * Description: POSIX capabilities of a task (Linux <linux/capability.h>,
 *              security/commoncap.c). kernel/process/capability.c owns
 *              the sets in process_t and their transformation rules.
 */

#pragma once

#include <stdbool.h>
#include <stdint.h>

#include <linux/capability.h>

struct process;

/* Every capability this kernel knows (Linux CAP_VALID_MASK). */
#define CAP_VALID_MASK ((1ULL << (CAP_LAST_CAP + 1)) - 1)

/*
 * Linux capable(): the caller has @cap over the whole system, the initial
 * user namespace. ns_capable() (<ir0/user_namespace.h>) asks about another.
 */
bool capable(int cap);

/*
 * Linux cap_safe_nice(): may the caller schedule @p, whose capabilities it
 * must have too? CAP_SYS_NICE lifts that. The uids are the caller's to check.
 */
bool cap_safe_nice(const struct process *p);

/* The sets of a task created without a parent: every capability. */
void cap_init_full(struct process *p);

/*
 * Linux cap_task_fix_setuid() for the setuid(2) family: called after the
 * uids of @p changed from @old_uid, @old_euid and @old_suid.
 */
void cap_task_fix_setuid(struct process *p, uint32_t old_uid,
			 uint32_t old_euid, uint32_t old_suid);

/*
 * Linux cap_bprm_creds_from_file() for an image without file
 * capabilities: called by execve once the new effective ids of @p are
 * set, with the ids it had before. Sets the saved ids too. A task that may
 * gain nothing (no_new_privs, or a tracer without CAP_SYS_PTRACE) goes back
 * to its real ids and gets no capability it did not have.
 */
void cap_bprm_creds_from_file(struct process *p, uint32_t old_euid,
			      uint32_t old_egid);

/*
 * Linux cap_task_prctl(): the capability options of prctl(2) (KEEPCAPS,
 * CAPBSET, SECUREBITS, CAP_AMBIENT). -ENOSYS for any other option.
 */
int64_t cap_task_prctl(int option, unsigned long arg2, unsigned long arg3,
		       unsigned long arg4, unsigned long arg5);
