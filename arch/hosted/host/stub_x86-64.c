/* SPDX-License-Identifier: GPL-3.0-only */
/**
 * IR0 Kernel - Hosted: the stub of a guest on x86-64
 *
 * Copyright (C) 2026 Iván Rodriguez
 *
 * File: stub_x86-64.c
 * Description: The code in the section ir0_stub runs in the guest, at its
 *              copy at STUB_BASE, with nothing else mapped: no libc, no
 *              globals, no calls out of the section (scripts/make/platform/
 *              hosted-link.mk builds this file to keep it so). The rest runs
 *              in this program, to set the stub up.
 */

#define _GNU_SOURCE

#include "../guest_regs_x86-64.h"
#include "stub.h"

#include <asm/prctl.h>
#include <linux/audit.h>
#include <linux/futex.h>
#include <linux/seccomp.h>
#include <signal.h>
#include <stddef.h>
#include <sys/mman.h>
#include <sys/prctl.h>
#include <sys/syscall.h>
#include <ucontext.h>

#define STUB __attribute__((section("ir0_stub")))
#define STUB_INLINE static inline __attribute__((always_inline))
/* struct _fpx_sw_bytes, in the FXSAVE image's unused bytes, says XSAVE. */
#define FP_SW_BYTES 464
#define FP_XSTATE_MAGIC1 0x46505853U
#define FP_XSTATE_SIZE (FP_SW_BYTES + 16)
/* XSTATE_BV, in the XSAVE header: x87 and SSE are given. */
#define XSAVE_XSTATE_BV GUEST_FXSAVE_SIZE
#define XSTATE_FP_SSE 3ULL
/* An error of a system call, in its return value. */
#define STUB_ERR_MAX 4095UL

_Static_assert((uint32_t)STUB_BASE == 0,
	       "the filter compares the high half of the address only");
_Static_assert(GUEST_NGREG == NGREG, "guest_regs_x86-64.h is mcontext_t");

STUB_INLINE long stub_syscall(long nr, long a, long b, long c, long d,
			      long e, long f)
{
	register long r10 __asm__("r10") = d;
	register long r8 __asm__("r8") = e;
	register long r9 __asm__("r9") = f;
	long ret;

	__asm__ volatile("syscall"
			 : "=a"(ret)
			 : "a"(nr), "D"(a), "S"(b), "d"(c), "r"(r10), "r"(r8),
			   "r"(r9)
			 : "rcx", "r11", "memory");
	return ret;
}

STUB_INLINE void stub_copy(void *dst, const void *src, unsigned long n)
{
	volatile uint64_t *d = dst;
	const volatile uint64_t *s = src;
	unsigned long i;

	for (i = 0; i < n / 8; i++)
		d[i] = s[i];
}

/* The bytes of vector state the host saved for this signal. */
STUB_INLINE uint32_t stub_vector_size(const uint8_t *fp)
{
	const volatile uint32_t *sw = (const volatile uint32_t *)(fp + FP_SW_BYTES);
	uint32_t size;

	if (!fp)
		return 0;
	if (sw[0] != FP_XSTATE_MAGIC1)
		return GUEST_FXSAVE_SIZE;
	size = *(const volatile uint32_t *)(fp + FP_XSTATE_SIZE);
	return size <= HOST_GUEST_VECTOR ? size : GUEST_FXSAVE_SIZE;
}

STUB static void stub_map(struct stub_data *d, const struct stub_op *op)
{
	long ret;

	ret = stub_syscall(SYS_mmap, (long)op->va, (long)op->size, op->prot,
			   MAP_SHARED | MAP_FIXED, d->ram_fd, (long)op->phys);
	/* Out of mappings: forget them all, as a full TLB would. */
	if ((unsigned long)ret > -STUB_ERR_MAX)
	{
		stub_syscall(SYS_munmap, 0, (long)STUB_BASE, 0, 0, 0, 0);
		stub_syscall(SYS_mmap, (long)op->va, (long)op->size, op->prot,
			     MAP_SHARED | MAP_FIXED, d->ram_fd, (long)op->phys);
	}
}

STUB static void stub_apply(struct stub_data *d)
{
	uint32_t i;

	if (d->unmap_all)
		stub_syscall(SYS_munmap, 0, (long)STUB_BASE, 0, 0, 0, 0);
	for (i = 0; i < d->nops; i++)
	{
		const struct stub_op *op = &d->ops[i];

		if (op->unmap)
			stub_syscall(SYS_munmap, (long)op->va, (long)op->size, 0,
				     0, 0, 0);
		else
			stub_map(d, op);
	}
	d->nops = 0;
	d->unmap_all = 0;
	if (d->regs.tls != d->cur_tls)
	{
		stub_syscall(SYS_arch_prctl, ARCH_SET_FS, (long)d->regs.tls, 0,
			     0, 0, 0);
		d->cur_tls = d->regs.tls;
	}
}

STUB static void stub_save(struct stub_data *d, int sig, const siginfo_t *info,
			   const ucontext_t *uc, uint32_t size)
{
	const uint8_t *fp = (const uint8_t *)uc->uc_mcontext.fpregs;
	int i;

	for (i = 0; i < GUEST_NGREG; i++)
		d->regs.reg[i] = (uint64_t)uc->uc_mcontext.gregs[i];
	if (fp)
		stub_copy(d->regs.vector, fp, size);
	d->stop.signal = sig;
	d->stop.code = info->si_code;
	d->stop.addr = (uintptr_t)info->si_addr;
	if (sig == SIGALRM)
		d->stop.why = HOST_GUEST_INTERRUPT;
	else if (sig == SIGSYS && info->si_arch == AUDIT_ARCH_X86_64)
		d->stop.why = HOST_GUEST_SYSCALL;
	else
		d->stop.why = HOST_GUEST_FAULT;
}

STUB static void stub_load(const struct stub_data *d, ucontext_t *uc,
			   uint32_t size)
{
	uint8_t *fp = (uint8_t *)uc->uc_mcontext.fpregs;
	int i;

	/* Not the segments: the host's own. */
	for (i = 0; i <= GUEST_EFL; i++)
		uc->uc_mcontext.gregs[i] = (greg_t)d->regs.reg[i];
	if (!fp)
		return;
	stub_copy(fp, d->regs.vector, size);
	if (size > GUEST_FXSAVE_SIZE)
		*(volatile uint64_t *)(fp + XSAVE_XSTATE_BV) |= XSTATE_FP_SSE;
}

/* Every signal of the guest: stop, and go on with what the kernel says. */
STUB void stub_signal(int sig, void *info, void *context)
{
	struct stub_data *d = (struct stub_data *)STUB_DATA;
	ucontext_t *uc = context;
	uint32_t size = stub_vector_size((const uint8_t *)uc->uc_mcontext.fpregs);

	if (d->started)
		stub_save(d, sig, info, uc, size);
	d->started = 1;
	d->vector_size = size;
	__atomic_store_n(&d->state, STUB_STOPPED, __ATOMIC_RELEASE);
	stub_syscall(SYS_futex, (long)&d->state, FUTEX_WAKE, 1, 0, 0, 0);
	while (__atomic_load_n(&d->state, __ATOMIC_ACQUIRE) != STUB_RUN)
		stub_syscall(SYS_futex, (long)&d->state, FUTEX_WAIT,
			     STUB_STOPPED, 0, 0, 0);
	stub_apply(d);
	stub_load(d, uc, size);
}

/*
 * The first code of the stub: nothing of this program stays, then the
 * filter, then the first stop, whose return is the guest's first run.
 */
STUB void stub_entry(void)
{
	struct stub_data *d = (struct stub_data *)STUB_DATA;
	long pid;

	stub_syscall(SYS_munmap, 0, (long)STUB_BASE, 0, 0, 0, 0);
	stub_syscall(SYS_munmap, (long)STUB_END,
		     (long)(STUB_HOST_TOP - STUB_END), 0, 0, 0, 0);
	d->cur_tls = ~(uint64_t)0;
	if (stub_syscall(SYS_prctl, PR_SET_NO_NEW_PRIVS, 1, 0, 0, 0, 0) != 0 ||
	    stub_syscall(SYS_seccomp, SECCOMP_SET_MODE_FILTER, 0,
			 (long)&d->prog, 0, 0, 0) != 0)
		stub_syscall(SYS_exit_group, 2, 0, 0, 0, 0, 0);
	pid = stub_syscall(SYS_getpid, 0, 0, 0, 0, 0, 0);
	stub_syscall(SYS_kill, pid, SIGALRM, 0, 0, 0, 0);
	for (;;)
		stub_syscall(SYS_exit_group, 3, 0, 0, 0, 0, 0);
}

/* The return of every handler of the stub. */
STUB __attribute__((naked)) void stub_restorer(void)
{
	__asm__ volatile("movl %0, %%eax\n\t"
			 "syscall\n\t"
			 "ud2" : : "i"(SYS_rt_sigreturn));
}

void stub_jump(uintptr_t entry, uintptr_t sp)
{
	/* As after a call: the entry finds its return address slot. */
	__asm__ volatile("leaq -8(%1), %%rsp\n\t"
			 "jmp *%0" : : "r"(entry), "r"(sp) : "memory");
	__builtin_unreachable();
}

/* Allowed from the stub's code; from anywhere else, SIGSYS. */
unsigned int stub_filter(struct sock_filter *filter, unsigned int max)
{
	const struct sock_filter prog[] = {
		BPF_STMT(BPF_LD | BPF_W | BPF_ABS,
			 offsetof(struct seccomp_data, arch)),
		BPF_JUMP(BPF_JMP | BPF_JEQ | BPF_K, AUDIT_ARCH_X86_64, 0, 5),
		BPF_STMT(BPF_LD | BPF_W | BPF_ABS,
			 offsetof(struct seccomp_data, instruction_pointer) + 4),
		BPF_JUMP(BPF_JMP | BPF_JEQ | BPF_K, (uint32_t)(STUB_BASE >> 32),
			 0, 3),
		BPF_STMT(BPF_LD | BPF_W | BPF_ABS,
			 offsetof(struct seccomp_data, instruction_pointer)),
		BPF_JUMP(BPF_JMP | BPF_JGE | BPF_K, (uint32_t)STUB_CODE_SIZE, 1,
			 0),
		BPF_STMT(BPF_RET | BPF_K, SECCOMP_RET_ALLOW),
		BPF_STMT(BPF_RET | BPF_K, SECCOMP_RET_TRAP),
	};
	unsigned int n = sizeof(prog) / sizeof(prog[0]);
	unsigned int i;

	if (n > max)
		return 0;
	for (i = 0; i < n; i++)
		filter[i] = prog[i];
	return n;
}
