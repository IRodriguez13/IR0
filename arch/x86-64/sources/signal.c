/**
 * IR0 Kernel — Core system software
 * Copyright (C) 2026  Iván Rodriguez
 *
 * This file is part of the IR0 Operating System.
 * Distributed under the terms of the GNU General Public License v3.0.
 * See the LICENSE file in the project root for full license information.
 *
 * File: signal.c
 * Description: x86-64 IRQ-frame ↔ sigcontext and handler redirect.
 */

/* SPDX-License-Identifier: GPL-3.0-only */

#include <ir0/signal_irq.h>
#include <ir0/task_access.h>
#include <ir0/syscall_frame.h>
#include <ir0/signals.h>
#include <ir0/fpu_backend.h>
#include <asm/debug_trap.h>
#include <asm/processor-flags.h>
#include <asm/segment.h>
#include <config.h>
#include <stddef.h>
#include <string.h>
#include "fpu_xstate.h"

/* orig_rax of what is no system call (Linux orig_ax). */
#define NO_SYSCALL UINT64_MAX
/* Linux uc_flags: uc_mcontext.fpregs points at XSAVE state. */
#define UC_FP_XSTATE 0x1UL
/* The frame has SS, which rt_sigreturn restores. */
#define UC_SIGCONTEXT_SS 0x2UL
/* It restores it even when 64-bit code cannot run on it. */
#define UC_STRICT_RESTORE_SS 0x4UL

uint64_t sigcontext_ip(const struct sigcontext *ctx)
{
	return ctx ? ctx->rip : 0;
}

uint64_t sigcontext_sp(const struct sigcontext *ctx)
{
	return ctx ? ctx->rsp : 0;
}

int signal_sigcontext_validate_and_sanitize(struct sigcontext *ctx)
{
    if (!ctx || !fpu_sanitize_sigcontext(ctx))
        return 0;
    ctx->rflags = ir0_rflags_sanitize_user(ctx->rflags | 2ULL | RFLAGS_IF);
    /*
     * Linux restore_sigcontext(): ring 3 whatever it says, and no more. An
     * RIP, CS or SS that is no good faults in the return to it, and that is
     * the program's SIGSEGV (isr_stubs_64.asm).
     */
    ctx->cs = (ctx->cs & 0xffffU) | SEGMENT_RPL_MASK;
    ctx->ss = (ctx->ss & 0xffffU) | SEGMENT_RPL_MASK;
    return 1;
}

void signal_fill_sigcontext_from_syscall_frame(struct sigcontext *ctx,
						    const struct arch_syscall_frame *sf,
						    uint64_t retval)
{
	if (!ctx || !sf)
		return;

	memset(ctx, 0, sizeof(*ctx));
	ctx->rip = sf->rip;
	ctx->rsp = sf->rsp;
	ctx->rflags = sf->rflags ? sf->rflags : (uint64_t)RFLAGS_IF;
	ctx->rax = retval;
	ctx->orig_rax = sf->orig_rax;
	ctx->rcx = sf->rcx;
	ctx->r11 = sf->r11;
	ctx->rdi = sf->rdi;
	ctx->rsi = sf->rsi;
	ctx->rdx = sf->rdx;
	ctx->r10 = sf->r10;
	ctx->r8 = sf->r8;
	ctx->r9 = sf->r9;
	ctx->rbx = sf->rbx;
	ctx->rbp = sf->rbp;
	ctx->r12 = sf->r12;
	ctx->r13 = sf->r13;
	ctx->r14 = sf->r14;
	ctx->r15 = sf->r15;
	ctx->cs = sf->cs;
	ctx->ss = sf->ss;
	fpu_save_sigcontext(ctx);
}

void signal_fill_syscall_frame_from_sigcontext(struct arch_syscall_frame *sf,
						    const struct sigcontext *ctx)
{
	if (!sf || !ctx)
		return;

	sf->rax = ctx->rax;
	/* A tracer changes the call at its entry stop through it. */
	sf->orig_rax = ctx->orig_rax;
	sf->rip = ctx->rip;
	sf->rsp = ctx->rsp;
	sf->rflags = ctx->rflags ? ctx->rflags : (uint64_t)RFLAGS_IF;
	sf->rdi = ctx->rdi;
	sf->rsi = ctx->rsi;
	sf->rdx = ctx->rdx;
	sf->r10 = ctx->r10;
	sf->r8 = ctx->r8;
	sf->r9 = ctx->r9;
	sf->rbx = ctx->rbx;
	sf->rbp = ctx->rbp;
	sf->r12 = ctx->r12;
	sf->r13 = ctx->r13;
	sf->r14 = ctx->r14;
	sf->r15 = ctx->r15;
	sf->rcx = ctx->rcx;
	sf->r11 = ctx->r11;
	sf->cs = (uint16_t)ctx->cs;
	sf->ss = (uint16_t)ctx->ss;
}

void signal_fill_sigcontext_from_irq_frame(struct sigcontext *ctx,
						const uint64_t *frame)
{
	if (!ctx || !frame)
		return;

	ctx->r15 = frame[-15];
	ctx->r14 = frame[-14];
	ctx->r13 = frame[-13];
	ctx->r12 = frame[-12];
	ctx->r11 = frame[-11];
	ctx->r10 = frame[-10];
	ctx->r9 = frame[-9];
	ctx->r8 = frame[-8];
	ctx->rdi = frame[-7];
	ctx->rsi = frame[-6];
	ctx->rbp = frame[-5];
	ctx->rbx = frame[-4];
	ctx->rdx = frame[-3];
	ctx->rcx = frame[-2];
	ctx->rax = frame[-1];
	ctx->orig_rax = NO_SYSCALL;
	ctx->rip = frame[2];
	ctx->cs = frame[3];
	ctx->rflags = frame[4];
	ctx->rsp = frame[5];
	ctx->ss = frame[6];
	fpu_save_sigcontext(ctx);
}

/*
 * A handler is 64-bit code, whatever it interrupts. SS stays when 64-bit
 * code can run on it: old DOSEMU reads there what the program had (Linux
 * setup_rt_frame()).
 */
static uint16_t handler_ss(uint16_t ss)
{
	return ss == USER_DATA_SEL || user_ss_valid(ss) ? ss : USER_DATA_SEL;
}

uint64_t irq_frame_sp(const uint64_t *frame)
{
	return frame ? frame[5] : 0;
}

void signal_redirect_irq_frame(uint64_t *frame, void *handler, int sig,
				    uint64_t new_sp, uint64_t info_addr,
				    uint64_t uctx_addr, int sa_siginfo,
				    uint64_t restorer)
{
	/* The handler's `ret` pops @restorer from SIGFRAME_RETURN_SLOT. */
	(void)restorer;
	if (!frame || !handler)
		return;

	fpu_signal_enter();
	/* Linux setup_rt_frame(): the handler starts with DF clear. */
	frame[4] &= ~(uint64_t)X86_EFLAGS_DF;
	frame[2] = (uint64_t)(uintptr_t)handler;
	frame[3] = USER_CODE_SEL;
	frame[6] = handler_ss((uint16_t)frame[6]);
	frame[5] = new_sp;
	frame[-7] = (uint64_t)(uint32_t)sig;
	if (sa_siginfo)
	{
		frame[-6] = info_addr;
		frame[-3] = uctx_addr;
	}
	else
	{
		frame[-6] = 0;
		frame[-3] = 0;
	}
}

void signal_set_return(struct arch_syscall_frame *sf, uint64_t restorer)
{
	/* The handler's `ret` pops the restorer from SIGFRAME_RETURN_SLOT. */
	(void)restorer;
	fpu_signal_enter();
	/* Linux setup_rt_frame(): the handler starts with DF clear. */
	if (!sf)
		return;
	sf->rflags &= ~(uint64_t)X86_EFLAGS_DF;
	sf->cs = USER_CODE_SEL;
	sf->ss = handler_ss(sf->ss);
}

/* Linux x86-64 ucontext_t. gregs follow the sigcontext register order. */
struct ir0_x86_ucontext
{
	unsigned long uc_flags;
	unsigned long uc_link;
	unsigned long ss_sp;
	int ss_flags;
	int ss_pad;
	unsigned long ss_size;
	unsigned long gregs[23];
	unsigned long fpregs;
	unsigned long reserved1[8];
	unsigned long sigmask[16];
};

_Static_assert(sizeof(struct ir0_x86_ucontext) == IR0_UCONTEXT_BYTES,
	       "x86-64 ucontext_t size");
_Static_assert(offsetof(struct ir0_x86_ucontext, gregs) + 16 * sizeof(unsigned long) == 168,
	       "x86-64 ucontext RIP offset");
/*
 * The handler's uc_mcontext.fpregs: the FP image of the frame's own
 * sigcontext, the one rt_sigreturn reads, so the frame holds one copy
 * (Linux's fpstate below the ucontext) and fits MINSIGSTKSZ.
 */
static uint64_t ucontext_fpregs_va(uint64_t user_va)
{
	return user_va - offsetof(struct sigframe, ucontext) +
	       offsetof(struct sigframe, ctx) +
	       offsetof(struct sigcontext, fpstate);
}

/*
 * Linux check_xstate_in_sigframe(): without both marks the image is an
 * FXSAVE area, and the AVX upper halves return to their init state.
 */
static void ucontext_fp_import(struct fpu_xstate *fp)
{
	uint32_t size;
	uint64_t xf = fpu_xstate_features(&size);

	if (fpu_xstate_marked(fp, xf, size))
		return;
	memset(&fp->xstate_bv, 0, sizeof(*fp) - sizeof(fp->legacy));
	fp->xstate_bv = xf & 3u;
}

void ucontext_export(const struct sigcontext *ctx, uint64_t user_va,
			  uint64_t mask, void *image)
{
	struct ir0_x86_ucontext *uc = image;

	if (!ctx || !image)
		return;
	memset(uc, 0, sizeof(*uc));
	uc->gregs[0] = ctx->r8;
	uc->gregs[1] = ctx->r9;
	uc->gregs[2] = ctx->r10;
	uc->gregs[3] = ctx->r11;
	uc->gregs[4] = ctx->r12;
	uc->gregs[5] = ctx->r13;
	uc->gregs[6] = ctx->r14;
	uc->gregs[7] = ctx->r15;
	uc->gregs[8] = ctx->rdi;
	uc->gregs[9] = ctx->rsi;
	uc->gregs[10] = ctx->rbp;
	uc->gregs[11] = ctx->rbx;
	uc->gregs[12] = ctx->rdx;
	uc->gregs[13] = ctx->rax;
	uc->gregs[14] = ctx->rcx;
	uc->gregs[15] = ctx->rsp;
	uc->gregs[16] = ctx->rip;
	uc->gregs[17] = ctx->rflags;
	uc->gregs[18] = (ctx->cs & 0xffffULL) | ((ctx->ss & 0xffffULL) << 48);
	uc->fpregs = ucontext_fpregs_va(user_va);
	if (fpu_xstate_features(0))
		uc->uc_flags |= UC_FP_XSTATE;
	uc->uc_flags |= UC_SIGCONTEXT_SS;
	if (ctx->cs == USER_CODE_SEL)
		uc->uc_flags |= UC_STRICT_RESTORE_SS;
	uc->sigmask[0] = mask;
}

void ucontext_import(const void *image, uint64_t user_va,
			  struct sigcontext *ctx, uint64_t *mask)
{
	const struct ir0_x86_ucontext *uc = image;

	if (!image || !ctx || !mask)
		return;
	ctx->r8 = uc->gregs[0];
	ctx->r9 = uc->gregs[1];
	ctx->r10 = uc->gregs[2];
	ctx->r11 = uc->gregs[3];
	ctx->r12 = uc->gregs[4];
	ctx->r13 = uc->gregs[5];
	ctx->r14 = uc->gregs[6];
	ctx->r15 = uc->gregs[7];
	ctx->rdi = uc->gregs[8];
	ctx->rsi = uc->gregs[9];
	ctx->rbp = uc->gregs[10];
	ctx->rbx = uc->gregs[11];
	ctx->rdx = uc->gregs[12];
	ctx->rax = uc->gregs[13];
	ctx->rcx = uc->gregs[14];
	ctx->rsp = uc->gregs[15];
	ctx->rip = uc->gregs[16];
	ctx->rflags = uc->gregs[17];
	/* Whatever the frame says: a restart would run a forged call. */
	ctx->orig_rax = NO_SYSCALL;
	/* cs, gs, fs, ss: 16 bits each. Linux restores neither gs nor fs. */
	ctx->cs = (uc->gregs[18] & 0xffffU) | SEGMENT_RPL_MASK;
	ctx->ss = (uc->gregs[18] >> 48) | SEGMENT_RPL_MASK;
	if (!(uc->uc_flags & UC_STRICT_RESTORE_SS) &&
	    ctx->cs == USER_CODE_SEL)
		ctx->ss = handler_ss((uint16_t)ctx->ss);
	if (uc->fpregs == ucontext_fpregs_va(user_va))
		ucontext_fp_import(&ctx->fpstate);
	*mask = uc->sigmask[0];
}
