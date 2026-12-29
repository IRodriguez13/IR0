/* SPDX-License-Identifier: GPL-3.0-only */
/* An ISA that runs programs of one ABI only: the kernel's own. */

#pragma once

#include <stdint.h>
#include <ir0/errno.h>
#include <ir0/signals.h>
#include <ir0/stat.h>

/* No address is of a 32-bit program. */
#define COMPAT_TASK_SIZE 0UL
#define COMPAT_ELF_ET_DYN_BASE 0UL
#define COMPAT_ELF_PLATFORM ""
#define COMPAT_ELF_MACHINE 0

struct arch_syscall_frame;
struct k_sigaction;
struct process;
struct sigcontext;

/* 1 when the ISA runs 32-bit programs of the ELF machine @machine. */
static inline int compat_elf_check_arch(uint16_t machine)
{
	(void)machine;
	return 0;
}

/* The task runs a new program next, of the 32-bit ABI if @compat. */
static inline void set_personality(struct process *p, int compat)
{
	(void)p;
	(void)compat;
}

/* 1 in a system call of the 32-bit ABI, 0 in one of the kernel's own. */
static inline int in_compat_syscall(void)
{
	return 0;
}

/* 1 in one of those whose struct timespec is of 32 bits. */
static inline int in_time32_syscall(void)
{
	return 0;
}

static inline int cp_stat64(void *ubuf, const stat_t *stat)
{
	(void)ubuf;
	(void)stat;
	return -EFAULT;
}

/* 1 when @regs, of a task, are those of 32-bit code. */
static inline int compat_user_mode(const struct arch_syscall_frame *regs)
{
	(void)regs;
	return 0;
}

static inline size_t compat_core_gregs(void *to, const void *native)
{
	(void)to;
	(void)native;
	return 0;
}

static inline void compat_core_set_gregs(void *native, const void *from)
{
	(void)native;
	(void)from;
}

static inline size_t compat_core_fpregs(const struct sigcontext *ctx, void *to)
{
	(void)ctx;
	(void)to;
	return 0;
}

/* No action has SA_COMPAT_ABI. */
static inline int compat_setup_frame(int sig, const struct k_sigaction *ka,
				     const siginfo_t *info, uint64_t mask,
				     const struct sigcontext *ctx,
				     struct arch_syscall_frame *regs)
{
	(void)sig;
	(void)ka;
	(void)info;
	(void)mask;
	(void)ctx;
	(void)regs;
	return -EFAULT;
}

static inline void
compat_redirect_irq_frame(uint64_t *frame,
			  const struct arch_syscall_frame *regs)
{
	(void)frame;
	(void)regs;
}
