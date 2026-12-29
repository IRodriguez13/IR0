/* SPDX-License-Identifier: GPL-3.0-only */
/* The 32-bit ABI of x86-64: i386 (Linux arch/x86/include/asm/compat.h). */

#pragma once

#include <stdint.h>
#include <ir0/signals.h>
#include <ir0/stat.h>

/* Linux IA32_PAGE_OFFSET: where the addresses of a 32-bit program end. */
#define COMPAT_TASK_SIZE 0xffffe000UL
/* Where a 32-bit ET_DYN program goes, a third of the way up. */
#define COMPAT_ELF_ET_DYN_BASE 0x56555000UL
#define COMPAT_ELF_PLATFORM "i686"
#define COMPAT_ELF_MACHINE 3	/* EM_386 */

struct arch_syscall_frame;
struct k_sigaction;
struct process;
struct sigcontext;

static inline int compat_elf_check_arch(uint16_t machine)
{
	return machine == COMPAT_ELF_MACHINE;
}

/*
 * @p runs a new program next: 32-bit code on the flat segments if @compat,
 * 64-bit code if not. What is left of the execve(2) belongs to no ABI
 * (Linux SET_PERSONALITY2() and start_thread()).
 */
void set_personality(struct process *p, int compat);

/*
 * 1 in a system call of the 32-bit ABI (int $0x80), whatever the program is:
 * the structures it points to have the layouts of i386.
 */
int in_compat_syscall(void);
/* 1 in one of those whose struct timespec is of 32 bits. */
int in_time32_syscall(void);

/* 1 when @regs, of a task, are those of 32-bit code (not user_64bit_mode()). */
int compat_user_mode(const struct arch_syscall_frame *regs);

/*
 * The registers of <ir0/elf_core.h> as 32-bit code sees them: from the native
 * elf_gregset_t at @native to that of i386 at @to, and back over what is at
 * @native; and the FSAVE image of @ctx. The size of what is at @to.
 */
size_t compat_core_gregs(void *to, const void *native);
void compat_core_set_gregs(void *native, const void *from);
size_t compat_core_fpregs(const struct sigcontext *ctx, void *to);

/* Write @stat as the struct stat64 of i386 to user memory. 0 or -EFAULT. */
int cp_stat64(void *ubuf, const stat_t *stat);

/*
 * Make @regs, the current task's, enter the handler of @sig in @ka, one of
 * the 32-bit ABI (SA_COMPAT_ABI), with its frame on the stack: @ctx is what
 * the signal interrupts, @mask what to block after it. 0, or -EFAULT when
 * there is no place for the frame.
 */
int compat_setup_frame(int sig, const struct k_sigaction *ka,
		       const siginfo_t *info, uint64_t mask,
		       const struct sigcontext *ctx,
		       struct arch_syscall_frame *regs);
/* The exception @frame returns to @regs instead. */
void compat_redirect_irq_frame(uint64_t *frame,
			       const struct arch_syscall_frame *regs);
