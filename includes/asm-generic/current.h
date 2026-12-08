/* SPDX-License-Identifier: GPL-3.0-only */
/*
 * The task running on this CPU (Linux include/asm-generic/current.h).
 * A single load of the per-CPU current_task: the result stays right even if
 * the caller migrates right after, because it is still the same task. An ISA
 * with a per-CPU base register replaces this with one base-relative load
 * (x86 %gs, arm64 TPIDR_EL1) once the per-CPU areas exist.
 */
#pragma once

#include <ir0/percpu.h>

static inline struct task *get_current(void)
{
	return cpu_local()->current_task;
}
