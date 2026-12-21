/* SPDX-License-Identifier: GPL-3.0-only */

#pragma once

#include <ir0/task.h>
#include <stdint.h>

/* What the files of the kernel half of hosted share. */

/*
 * Tell the address sanitizer of a switch to the stack @next_sp is in, and on
 * the other side that it was made. Nothing in a build without it.
 */
#if defined(IR0_KASAN)
void hosted_kasan_switch(uintptr_t next_sp);
void hosted_kasan_switched(void);
#else
static inline void hosted_kasan_switch(uintptr_t next_sp)
{
	(void)next_sp;
}

static inline void hosted_kasan_switched(void)
{
}
#endif

/* Register the disks the command line names. */
int hosted_disks_init(void);
/* The power operations of the platform: leaving the program. */
void hosted_platform_register(void);

/*
 * switch_<isa>.S: save this task on its stack, note that in *@prev_sp and go
 * on on @next_sp. Returns the task that ran here before.
 */
task_t *hosted_switch(task_t *prev, uint64_t *prev_sp, uint64_t next_sp);
