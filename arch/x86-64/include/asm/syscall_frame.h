/**
 * IR0 Kernel — Core system software
 * Copyright (C) 2026  Iván Rodriguez
 *
 * This file is part of the IR0 Operating System.
 * Distributed under the terms of the GNU General Public License v3.0.
 * See the LICENSE file in the project root for full license information.
 *
 * File: syscall_frame.h
 * Description: Linux x86-64 syscall user-frame (pt_regs subset) and accessors.
 */

/* SPDX-License-Identifier: GPL-3.0-only */

#pragma once

#include <stdint.h>

/*
 * Layout matches syscall_insn_entry_64.asm capture. Portable code must use
 * syscall_frame_ip/sp/flags/arg — not these GPR names.
 */
typedef struct arch_syscall_frame
{
	uint64_t rip;
	uint64_t rflags;
	uint64_t rsp;
	uint64_t rbx;
	uint64_t rbp;
	uint64_t r12;
	uint64_t r13;
	uint64_t r14;
	uint64_t r15;
	uint64_t rdi;
	uint64_t rsi;
	uint64_t rdx;
	uint64_t r10;
	uint64_t r8;
	uint64_t r9;
	uint64_t rax;      /* return value; the syscall number at entry */
	uint64_t orig_rax; /* syscall number, kept for a restart */
	/*
	 * syscall clobbers rcx/r11 with the user rip/rflags; an interrupted
	 * task or an rt_sigreturn context brings its own (Linux pt_regs).
	 */
	uint64_t rcx;
	uint64_t r11;
	/*
	 * The 64-bit code of a system call, or what an interrupted task had:
	 * maybe 32-bit code.
	 */
	uint16_t cs;
	uint16_t ss;
	/*
	 * The system call is of the 32-bit ABI (int $0x80): its number and
	 * arguments are the low halves of other registers. Says nothing
	 * outside a system call.
	 */
	uint8_t ia32;
} arch_syscall_frame_t;

static inline uint64_t syscall_frame_ip(const arch_syscall_frame_t *sf)
{
	return sf ? sf->rip : 0;
}

static inline uint64_t syscall_frame_sp(const arch_syscall_frame_t *sf)
{
	return sf ? sf->rsp : 0;
}

static inline uint64_t syscall_frame_flags(const arch_syscall_frame_t *sf)
{
	return sf ? sf->rflags : 0;
}

static inline void syscall_frame_set_ip(arch_syscall_frame_t *sf, uint64_t ip)
{
	if (sf)
		sf->rip = ip;
}

static inline void syscall_frame_set_sp(arch_syscall_frame_t *sf, uint64_t sp)
{
	if (sf)
		sf->rsp = sp;
}

static inline void syscall_frame_set_flags(arch_syscall_frame_t *sf,
						uint64_t flags)
{
	if (sf)
		sf->rflags = flags;
}

/* Linux i386 syscall ABI: 0=ebx, 1=ecx, 2=edx, 3=esi, 4=edi, 5=ebp. */
static inline uint32_t syscall_frame_arg_ia32(const arch_syscall_frame_t *sf,
					      unsigned n)
{
	switch (n)
	{
	case 0:
		return (uint32_t)sf->rbx;
	case 1:
		return (uint32_t)sf->rcx;
	case 2:
		return (uint32_t)sf->rdx;
	case 3:
		return (uint32_t)sf->rsi;
	case 4:
		return (uint32_t)sf->rdi;
	case 5:
		return (uint32_t)sf->rbp;
	default:
		return 0;
	}
}

/* Linux x86-64 syscall ABI: 0=rdi, 1=rsi, 2=rdx, 3=r10, 4=r8, 5=r9. */
static inline uint64_t syscall_frame_arg(const arch_syscall_frame_t *sf,
					      unsigned n)
{
	if (!sf)
		return 0;
	if (sf->ia32)
		return syscall_frame_arg_ia32(sf, n);
	switch (n)
	{
	case 0:
		return sf->rdi;
	case 1:
		return sf->rsi;
	case 2:
		return sf->rdx;
	case 3:
		return sf->r10;
	case 4:
		return sf->r8;
	case 5:
		return sf->r9;
	default:
		return 0;
	}
}

/* Of a signal handler too, which is 64-bit code whatever @sf was. */
static inline void syscall_frame_set_arg(arch_syscall_frame_t *sf,
					      unsigned n, uint64_t v)
{
	if (!sf)
		return;
	switch (n)
	{
	case 0:
		sf->rdi = v;
		break;
	case 1:
		sf->rsi = v;
		break;
	case 2:
		sf->rdx = v;
		break;
	case 3:
		sf->r10 = v;
		break;
	case 4:
		sf->r8 = v;
		break;
	case 5:
		sf->r9 = v;
		break;
	default:
		break;
	}
}

/* The syscall return register (Linux pt_regs ax). */
static inline uint64_t syscall_frame_return(const arch_syscall_frame_t *sf)
{
	return sf->rax;
}

static inline void syscall_frame_set_return(arch_syscall_frame_t *sf,
					    uint64_t value)
{
	sf->rax = value;
}

/*
 * Linux x86 restart: back over the syscall instruction, 0f 05 or cd 80, with
 * the syscall number in rax again, so returning re-issues the call.
 */
static inline void syscall_frame_restart(arch_syscall_frame_t *sf)
{
	sf->rip -= 2;
	sf->rax = sf->orig_rax;
}

/* The same as restart_syscall(2) of its ABI: 219, or 0 by int 0x80. */
static inline void syscall_frame_restart_block(arch_syscall_frame_t *sf)
{
	sf->rip -= 2;
	sf->rax = sf->ia32 ? 0 : 219;
}

/*
 * The syscall number of the call in @sf (Linux pt_regs orig_ax). It is an
 * int in the 32-bit ABI: what a tracer writes there as -1 is -1.
 */
static inline uint64_t syscall_frame_nr(const arch_syscall_frame_t *sf)
{
	return sf->ia32 ? (uint64_t)(int32_t)sf->orig_rax : sf->orig_rax;
}

/* Whose numbers those are: Linux AUDIT_ARCH_I386 or AUDIT_ARCH_X86_64. */
static inline uint32_t syscall_get_arch(const arch_syscall_frame_t *sf)
{
	return sf->ia32 ? 0x40000003U : 0xC000003EU;
}

/* The registers as the call found them (Linux syscall_rollback()). */
static inline void syscall_frame_rollback(arch_syscall_frame_t *sf)
{
	sf->rax = sf->orig_rax;
}

static inline void syscall_frame_set_nr(arch_syscall_frame_t *sf, uint64_t nr)
{
	sf->orig_rax = nr;
}

/*
 * A tracer sees a syscall entry with ax = -ENOSYS (Linux x86 entry), the
 * result of a call it turns into number -1.
 */
static inline void syscall_frame_trace_entry(arch_syscall_frame_t *sf)
{
	sf->rax = (uint64_t)-38;
}
