/* SPDX-License-Identifier: GPL-3.0-only */
/* The user's segment registers and the tables they select from. */

#pragma once

#include <stdint.h>

struct mm_struct;
struct task;

/* The LDT of the running CPU follows @mm (NULL: none). IRQs off. */
void ldt_switch(struct mm_struct *mm);
/* The descriptor @sel selects in @mm's LDT, or 0. */
uint64_t ldt_descriptor(const struct mm_struct *mm, uint16_t sel);

/* DS, ES, FS, GS and the user bases of FS and GS. IRQs off. */
void segments_save(struct task *t);
void segments_switch(struct task *prev, struct task *next);
/* @child, that has not run, starts with those of @parent, the current task. */
void segments_fork(struct task *child, struct task *parent);
/* DS and ES again, where they select from the LDT, that has changed. */
void segments_refresh_ldt(void);
