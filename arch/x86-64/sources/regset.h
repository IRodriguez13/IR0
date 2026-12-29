/* SPDX-License-Identifier: GPL-3.0-only */
/* What the register tables of the two x86 ABIs share (Linux fpu/regset.h). */

#pragma once

struct process;

/* user_regs_struct of 64 bits: 27 registers (ELF_NGREG). */
#define X86_64_NGREG 27

int genregs_get(struct process *t, void *to);
int genregs_set(struct process *t, const void *from);
/* The FXSAVE image: struct user_i387_struct, user32_fxsr_struct of i386. */
int xfpregs_get(struct process *t, void *to);
int xfpregs_set(struct process *t, const void *from);
/* The XSAVE image, with XCR0 where Linux has it. */
int xstateregs_get(struct process *t, void *to);
int xstateregs_set(struct process *t, const void *from);
