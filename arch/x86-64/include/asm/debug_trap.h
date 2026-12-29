/* SPDX-License-Identifier: GPL-3.0-only */
/* #DB and the debug registers of a task. */

#pragma once

#include <stdint.h>

struct task;

/* This CPU's debug registers, that match nothing. */
void debug_trap_init(void);

/* The flags ring 3 may have, IF always set. */
uint64_t ir0_rflags_sanitize_user(uint64_t rflags);

/*
 * #DB of ring 3, its frame at @stack (vector, error, RIP, CS, RFLAGS): the
 * si_code of its SIGTRAP, 0 when there is none to send.
 */
int debug_trap_user(uint64_t *stack);
/* #DB of ring 0: the program's too. It goes on. */
void debug_trap_kernel(uint64_t *stack);

/* The CPU goes from @prev (NULL: none) to @next. IRQs off. */
void debugregs_switch(const struct task *prev, const struct task *next);
/* @t, that is current or has not run, watches nothing. */
void debugregs_flush(struct task *t);

/* DR0 to DR7 of stopped @t (Linux functions of the same names). */
uint64_t ptrace_get_debugreg(struct task *t, unsigned int regno);
int ptrace_set_debugreg(struct task *t, unsigned int regno, uint64_t val);
