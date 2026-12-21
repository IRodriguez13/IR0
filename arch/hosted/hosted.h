/* SPDX-License-Identifier: GPL-3.0-only */

#pragma once

#include <ir0/task.h>
#include <stdint.h>

/* What the files of the kernel half of hosted share. */

/* Register the disks the command line names. */
int hosted_disks_init(void);
/* The power operations of the platform: leaving the program. */
void hosted_platform_register(void);

/*
 * switch_<isa>.S: save this task on its stack, note that in *@prev_sp and go
 * on on @next_sp. Returns the task that ran here before.
 */
task_t *hosted_switch(task_t *prev, uint64_t *prev_sp, uint64_t next_sp);
