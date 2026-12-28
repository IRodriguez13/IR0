/**
 * IR0 Kernel — Core system software
 * Copyright (C) 2026  Iván Rodriguez
 *
 * This file is part of the IR0 Operating System.
 * Distributed under the terms of the GNU General Public License v3.0.
 * See the LICENSE file in the project root for full license information.
 *
 * File: elf_core.h
 * Description: Per-ISA register images of an ELF core dump (Linux
 *              elf_core_copy_regs() / elf_core_copy_task_fpregs()). Each ISA
 *              implements them in arch/<isa>/sources/elf_core.c.
 */

/* SPDX-License-Identifier: GPL-3.0-only */

#pragma once

#include <stddef.h>
#include <stdint.h>

struct sigcontext;
struct task;

/* Room for the largest register image any ISA writes. */
#define ELF_CORE_REGS_MAX 640

/* e_machine of this ISA's core files (EM_X86_64, EM_AARCH64). */
uint16_t elf_core_machine(void);

/*
 * elf_gregset_t of NT_PRSTATUS (x86-64 user_regs_struct, arm64
 * user_pt_regs) for the user state @ctx and the thread pointer @tls.
 * Returns its size in bytes.
 */
size_t elf_core_gregs(const struct sigcontext *ctx, uint64_t tls, void *out);

/*
 * The reverse, for ptrace SETREGS: @ctx and *@tls from the elf_gregset_t
 * image @in. The caller sanitizes @ctx before it reaches a frame.
 */
void elf_core_set_gregs(struct sigcontext *ctx, uint64_t *tls, const void *in);

/*
 * The registers of that image the task keeps outside its frame, over what
 * the two above did (x86-64: DS, ES, FS, GS and their bases). @t is current
 * or does not run; the setter's does not run. -EIO, and nothing changes, when
 * @in has a value Linux refuses.
 */
void elf_core_thread_gregs(const struct task *t, void *out);
int elf_core_set_thread_gregs(struct task *t, const void *in);

/*
 * NT_PRFPREG body (x86-64 user_i387_struct, arm64 user_fpsimd_state) for
 * the FP/SIMD state saved in @ctx. Returns its size in bytes.
 */
size_t elf_core_fpregs(const struct sigcontext *ctx, void *out);
