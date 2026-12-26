/* SPDX-License-Identifier: GPL-3.0-only */

#pragma once

#include <asm/ptrace.h>

/* The vector registers of this CPU, to @state and from it. */
void fpsimd_save(struct user_fpsimd_state *state);
void fpsimd_load(const struct user_fpsimd_state *state);
