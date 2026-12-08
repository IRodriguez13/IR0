/* SPDX-License-Identifier: GPL-3.0-only */
#pragma once

#include <stdint.h>

struct task;

/*
 * asm/context/switch_x64.asm. switch_context_x64() returns "last" when
 * @prev runs again. A user task that has never run continues on
 * @next_kstack_top in ret_from_fork(last, NULL).
 */
struct task *switch_context_x64(struct task *prev, struct task *next,
				uint64_t next_kstack_top);
void switch_to_user_task_asm(const struct task *task);

/* Called from switch_x64.asm when a resumed RIP is outside kernel text. */
void switch_report_bad_ret(uint64_t rip, struct task *task);
