/* SPDX-License-Identifier: GPL-3.0-only */
/**
 * IR0 Kernel — Core system software
 * Copyright (C) 2026  Iván Rodriguez
 *
 * This file is part of the IR0 Operating System.
 * Distributed under the terms of the GNU General Public License v3.0.
 * See the LICENSE file in the project root for full license information.
 *
 * File: signal_ia32.c
 * Description: Signal frames of i386 (Linux arch/x86/kernel/signal_32.c).
 *
 * A handler set with the 32-bit rt_sigaction(2) runs as 32-bit code, on one
 * of two frames: with SA_SIGINFO the one with a siginfo and a ucontext, that
 * rt_sigreturn(2) reads back, else the older one, of sigreturn(2). What comes
 * back is the program's, whatever it wrote there: it may only be what ring 3
 * can have.
 */

#include <ir0/compat.h>
#include <ir0/copy_user.h>
#include <ir0/cpu.h>
#include <ir0/errno.h>
#include <ir0/fpu_backend.h>
#include <ir0/process.h>
#include <ir0/signals.h>
#include <ir0/syscall_frame.h>
#include <asm/debug_trap.h>
#include <asm/processor-flags.h>
#include <asm/segment.h>
#include <asm/unistd_32.h>
#include <stddef.h>
#include <string.h>
#include "fpu_xstate.h"
#include "ia32_syscall.h"
#include "segment.h"

/* XRSTOR wants its image there; Linux leaves it so in the frame. */
#define FP_IMAGE_ALIGN		64UL
#define FXSAVE_BYTES		512U
/* i386 ABI: the stack is aligned to 16 before the call pushes. */
#define FRAME_ALIGN		16UL
/* uc_flags: the FP state is an XSAVE image. */
#define IA32_UC_FP_XSTATE	1U
/* Past the highest address 32-bit code can have in ESP. */
#define IA32_STACK_LIMIT	(1ULL << 32)

/* struct sigcontext_32 of <asm/sigcontext.h>. */
struct ia32_sigcontext
{
	uint16_t gs, gsh;
	uint16_t fs, fsh;
	uint16_t es, esh;
	uint16_t ds, dsh;
	uint32_t di;
	uint32_t si;
	uint32_t bp;
	uint32_t sp;
	uint32_t bx;
	uint32_t dx;
	uint32_t cx;
	uint32_t ax;
	uint32_t trapno;
	uint32_t err;
	uint32_t ip;
	uint16_t cs, csh;
	uint32_t flags;
	uint32_t sp_at_signal;
	uint16_t ss, ssh;
	uint32_t fpstate;
	uint32_t oldmask;
	uint32_t cr2;
};

/* The FSAVE image, with which the FP state of a frame starts. */
struct ia32_fregs
{
	uint32_t cwd;
	uint32_t swd;
	uint32_t twd;
	uint32_t fip;
	uint32_t fcs;
	uint32_t foo;
	uint32_t fos;
	uint8_t st[80];
	uint16_t status;
	uint16_t magic;
};

/* movl $nr, %eax; int $0x80, after a popl %eax or not: debuggers know them. */
struct ia32_retcode
{
	uint16_t poplmovl;
	uint32_t nr;
	uint16_t int80;
} __attribute__((packed));

struct ia32_rt_retcode
{
	uint8_t movl;
	uint32_t nr;
	uint16_t int80;
	uint8_t pad;
} __attribute__((packed));

struct sigframe_ia32
{
	uint32_t pretcode;
	int32_t sig;
	struct ia32_sigcontext sc;
	uint8_t fpstate_unused[624];
	uint32_t extramask;
	struct ia32_retcode retcode;
};

struct ucontext_ia32
{
	uint32_t uc_flags;
	uint32_t uc_link;
	struct compat_sigaltstack uc_stack;
	struct ia32_sigcontext uc_mcontext;
	uint32_t uc_sigmask[2];
};

struct rt_sigframe_ia32
{
	uint32_t pretcode;
	int32_t sig;
	uint32_t pinfo;
	uint32_t puc;
	uint8_t info[COMPAT_SIGINFO_BYTES];
	struct ucontext_ia32 uc;
	struct ia32_rt_retcode retcode;
};

_Static_assert(sizeof(struct ia32_sigcontext) == 88, "i386 sigcontext");
_Static_assert(sizeof(struct ia32_fregs) == 112, "i386 FSAVE image");
_Static_assert(sizeof(struct sigframe_ia32) == 732, "i386 sigframe");
_Static_assert(sizeof(struct ucontext_ia32) == 116, "i386 ucontext");
_Static_assert(sizeof(struct rt_sigframe_ia32) == 268, "i386 rt_sigframe");

/* The image after the FSAVE one: XSAVE and its closing mark, or FXSAVE. */
static uint32_t fp_image_bytes(void)
{
	uint32_t size;

	return fpu_xstate_features(&size) ?
		       size + (uint32_t)sizeof(uint32_t) : FXSAVE_BYTES;
}

/*
 * Linux get_sigframe() for a frame of @size bytes under @sp: where it goes,
 * and in @fpstate the FP state above it. 0 when that is no stack of 32-bit
 * code or not all of it fits in the alternate one.
 */
static uint64_t get_sigframe(const process_t *p, const struct k_sigaction *ka,
			     uint64_t sp, size_t size, uint64_t *fpstate)
{
	int altstack = process_on_altstack(p, sp);

	if ((ka->flags & SA_ONSTACK) && p->sas_ss_size != 0 && !altstack)
	{
		sp = p->sas_ss_sp + p->sas_ss_size;
		altstack = 1;
	}
	if (sp > IA32_STACK_LIMIT ||
	    sp < size + sizeof(struct ia32_fregs) + fp_image_bytes() +
			    FP_IMAGE_ALIGN + FRAME_ALIGN)
		return 0;
	*fpstate = ((sp - fp_image_bytes()) & ~(FP_IMAGE_ALIGN - 1)) -
		   sizeof(struct ia32_fregs);
	sp = ((*fpstate - size + 4) & ~(FRAME_ALIGN - 1)) - 4;
	return altstack && !process_on_altstack(p, sp) ? 0 : sp;
}

/* Linux copy_fpstate_to_sigframe(). */
static int put_fpstate(uint64_t to, const struct sigcontext *ctx, uint16_t ds)
{
	const uint64_t image = to + sizeof(struct ia32_fregs);
	uint32_t extended;
	struct ia32_fregs fregs;

	if (ia32_fsave_from_fxsave((const uint8_t *)&ctx->fpstate, FXSAVE_BYTES,
				   (uint8_t *)&fregs, sizeof(fregs)) < 0)
		return -EFAULT;
	fregs.fcs = (uint32_t)ctx->cs & 0xffffU;
	fregs.fos = ds | 0xffff0000U;
	if (copy_to_user((void *)to, &fregs, sizeof(fregs)) != 0 ||
	    copy_to_user((void *)image, &ctx->fpstate, fp_image_bytes()) != 0)
		return -EFAULT;
	if (!fpu_xstate_features(NULL))
		return 0;
	/* The size says all there is from the FSAVE image on. */
	extended = fp_image_bytes() + (uint32_t)sizeof(fregs);
	return copy_to_user((void *)(image + FPU_SW_BYTES_OFF +
				     offsetof(struct fpu_sw_bytes, extended_size)),
			    &extended, sizeof(extended)) != 0 ? -EFAULT : 0;
}

/* Linux ia32_setup_sigcontext(). */
static void setup_sigcontext(struct ia32_sigcontext *sc, process_t *p,
			     const struct sigcontext *ctx, uint64_t fpstate,
			     uint64_t mask)
{
	unsigned long flags = irq_save();

	segments_save(&p->task);
	irq_restore(flags);
	sc->gs = p->task.arch.gs;
	sc->fs = p->task.arch.fs;
	sc->es = p->task.arch.es;
	sc->ds = p->task.arch.ds;
	sc->di = (uint32_t)ctx->rdi;
	sc->si = (uint32_t)ctx->rsi;
	sc->bp = (uint32_t)ctx->rbp;
	sc->sp = (uint32_t)ctx->rsp;
	sc->bx = (uint32_t)ctx->rbx;
	sc->dx = (uint32_t)ctx->rdx;
	sc->cx = (uint32_t)ctx->rcx;
	sc->ax = (uint32_t)ctx->rax;
	sc->ip = (uint32_t)ctx->rip;
	sc->cs = (uint16_t)ctx->cs;
	sc->flags = (uint32_t)ctx->rflags;
	sc->sp_at_signal = (uint32_t)ctx->rsp;
	sc->ss = (uint16_t)ctx->ss;
	sc->fpstate = (uint32_t)fpstate;
	sc->oldmask = (uint32_t)mask;
}

/*
 * Where the handler returns to. i386 lets a program not say it: Linux has a
 * place for it in the 32-bit vDSO, and without one it is the code in the
 * frame, on a stack that runs none, so that is a SIGSEGV after the handler.
 */
static uint32_t handler_return(const struct k_sigaction *ka, uint64_t retcode)
{
	return (uint32_t)((ka->flags & SA_RESTORER) ? (uint64_t)ka->restorer
						    : retcode);
}

/* Linux ia32_setup_frame(). Where the frame is, or 0. */
static uint64_t setup_frame(process_t *p, int sig, const struct k_sigaction *ka,
			    uint64_t mask, const struct sigcontext *ctx)
{
	struct sigframe_ia32 frame;
	uint64_t fpstate;
	uint64_t at = get_sigframe(p, ka, ctx->rsp, sizeof(frame), &fpstate);

	if (!at)
		return 0;
	memset(&frame, 0, sizeof(frame));
	frame.pretcode = handler_return(
		ka, at + offsetof(struct sigframe_ia32, retcode));
	frame.sig = sig;
	setup_sigcontext(&frame.sc, p, ctx, fpstate, mask);
	frame.extramask = (uint32_t)(mask >> 32);
	frame.retcode.poplmovl = 0xb858;
	frame.retcode.nr = __NR_sigreturn;
	frame.retcode.int80 = 0x80cd;
	if (put_fpstate(fpstate, ctx, frame.sc.ds) != 0 ||
	    copy_to_user((void *)at, &frame, sizeof(frame)) != 0)
		return 0;
	return at;
}

/* Linux ia32_setup_rt_frame(). */
static uint64_t setup_rt_frame(process_t *p, int sig,
			       const struct k_sigaction *ka,
			       const siginfo_t *info, uint64_t mask,
			       const struct sigcontext *ctx)
{
	struct rt_sigframe_ia32 frame;
	uint64_t fpstate;
	uint64_t at = get_sigframe(p, ka, ctx->rsp, sizeof(frame), &fpstate);

	if (!at)
		return 0;
	memset(&frame, 0, sizeof(frame));
	frame.pretcode = handler_return(
		ka, at + offsetof(struct rt_sigframe_ia32, retcode));
	frame.sig = sig;
	frame.pinfo = (uint32_t)(at + offsetof(struct rt_sigframe_ia32, info));
	frame.puc = (uint32_t)(at + offsetof(struct rt_sigframe_ia32, uc));
	if (siginfo_to_compat((const uint8_t *)info, sizeof(*info), frame.info,
			      sizeof(frame.info)) < 0)
		return 0;
	frame.uc.uc_flags = fpu_xstate_features(NULL) ? IA32_UC_FP_XSTATE : 0;
	frame.uc.uc_stack.ss_sp = (compat_uptr_t)p->sas_ss_sp;
	frame.uc.uc_stack.ss_flags = p->sas_ss_flags;
	frame.uc.uc_stack.ss_size = (uint32_t)p->sas_ss_size;
	setup_sigcontext(&frame.uc.uc_mcontext, p, ctx, fpstate, mask);
	frame.uc.uc_sigmask[0] = (uint32_t)mask;
	frame.uc.uc_sigmask[1] = (uint32_t)(mask >> 32);
	frame.retcode.movl = 0xb8;
	frame.retcode.nr = __NR_rt_sigreturn;
	frame.retcode.int80 = 0x80cd;
	if (put_fpstate(fpstate, ctx, frame.uc.uc_mcontext.ds) != 0 ||
	    copy_to_user((void *)at, &frame, sizeof(frame)) != 0)
		return 0;
	return at;
}

int compat_setup_frame(int sig, const struct k_sigaction *ka,
		       const siginfo_t *info, uint64_t mask,
		       const struct sigcontext *ctx,
		       struct arch_syscall_frame *regs)
{
	process_t *p = process_get_current();
	const int rt = (ka->flags & SA_SIGINFO) != 0;
	uint64_t at = rt ? setup_rt_frame(p, sig, ka, info, mask, ctx)
			 : setup_frame(p, sig, ka, mask, ctx);

	if (!at)
		return -EFAULT;
	regs->rax = (uint32_t)sig;
	regs->rdx = rt ? at + offsetof(struct rt_sigframe_ia32, info) : 0;
	regs->rcx = rt ? at + offsetof(struct rt_sigframe_ia32, uc) : 0;
	regs->rsp = at;
	regs->rip = (uint32_t)(uintptr_t)ka->handler;
	regs->rflags &= ~(uint64_t)(X86_EFLAGS_DF | X86_EFLAGS_RF |
				    X86_EFLAGS_TF);
	regs->cs = USER32_CODE_SEL;
	regs->ss = USER_DATA_SEL;
	segments_start_ia32(&p->task);
	fpu_signal_enter();
	return 0;
}

/*
 * Linux fpu__restore_sig(): the registers from the FXSAVE or XSAVE image,
 * and what the FSAVE one says of the x87 over them. Without any, the state a
 * program starts with.
 */
static int restore_fpstate(process_t *p, uint32_t from)
{
	const uint64_t image = (uint64_t)from + sizeof(struct ia32_fregs);
	const uint32_t rest = fp_image_bytes() - FXSAVE_BYTES;
	struct ia32_fregs fregs;
	struct sigcontext ctx;

	if (!from)
	{
		fpu_flush_thread(&p->task);
		return 0;
	}
	memset(&ctx, 0, sizeof(ctx));
	if (copy_from_user(&fregs, (const void *)(uintptr_t)from,
			   sizeof(fregs)) != 0 ||
	    copy_from_user(&ctx.fpstate, (const void *)image, FXSAVE_BYTES) != 0)
		return -EFAULT;
	if (rest && fpu_xstate_announced(&ctx.fpstate) &&
	    copy_from_user((uint8_t *)&ctx.fpstate + FXSAVE_BYTES,
			   (const void *)(image + FXSAVE_BYTES), rest) != 0)
		return -EFAULT;
	fpu_xstate_import(&ctx.fpstate);
	if (ia32_fsave_to_fxsave((const uint8_t *)&fregs, sizeof(fregs),
				 (uint8_t *)&ctx.fpstate, FXSAVE_BYTES) < 0 ||
	    !fpu_sanitize_sigcontext(&ctx))
		return -EFAULT;
	fpu_load_sigcontext(&p->task, &ctx);
	return 0;
}

/*
 * Linux ia32_restore_sigcontext(): the registers i386 has, 32 bits of each,
 * with what ring 3 may have in CS, SS and the flags. A selector or an address
 * that is no good is the program's fault once it is back.
 */
static int restore_sigcontext(process_t *p, const struct ia32_sigcontext *sc)
{
	syscall_user_frame_t *regs = &p->syscall_frame;

	regs->rbx = sc->bx;
	regs->rcx = sc->cx;
	regs->rdx = sc->dx;
	regs->rsi = sc->si;
	regs->rdi = sc->di;
	regs->rbp = sc->bp;
	regs->rax = sc->ax;
	regs->rsp = sc->sp;
	regs->rip = sc->ip;
	regs->cs = sc->cs | SEGMENT_RPL_MASK;
	regs->ss = sc->ss | SEGMENT_RPL_MASK;
	regs->rflags = ir0_rflags_sanitize_user(sc->flags | X86_EFLAGS_FIXED |
						X86_EFLAGS_IF);
	/* No system call: nothing to start again, whatever EAX says. */
	regs->orig_rax = UINT64_MAX;
	segments_restore_ia32(&p->task, sc->ds, sc->es, sc->fs, sc->gs);
	return restore_fpstate(p, sc->fpstate);
}

int64_t ia32_sigreturn(void)
{
	process_t *p = process_get_current();
	/* The handler took the return address, the code after it the signal. */
	const uint64_t at = p->syscall_frame.rsp - 8;
	struct sigframe_ia32 frame;

	if (copy_from_user(&frame, (const void *)at, sizeof(frame)) != 0)
		goto bad;
	set_current_blocked(frame.sc.oldmask | (uint64_t)frame.extramask << 32);
	if (restore_sigcontext(p, &frame.sc) != 0)
		goto bad;
	return (int64_t)p->syscall_frame.rax;
bad:
	force_sigsegv(0);
	return 0;
}

int64_t ia32_rt_sigreturn(void)
{
	process_t *p = process_get_current();
	const uint64_t at = p->syscall_frame.rsp - 4;
	struct rt_sigframe_ia32 frame;
	struct sigaltstack ss;

	if (copy_from_user(&frame, (const void *)at, sizeof(frame)) != 0)
		goto bad;
	set_current_blocked(frame.uc.uc_sigmask[0] |
			    (uint64_t)frame.uc.uc_sigmask[1] << 32);
	if (restore_sigcontext(p, &frame.uc.uc_mcontext) != 0)
		goto bad;
	/* Linux restore_altstack(): one that is not valid changes nothing. */
	sigaltstack_from_compat(&ss, &frame.uc.uc_stack);
	(void)do_sigaltstack(&ss, NULL);
	return (int64_t)p->syscall_frame.rax;
bad:
	force_sigsegv(0);
	return 0;
}
