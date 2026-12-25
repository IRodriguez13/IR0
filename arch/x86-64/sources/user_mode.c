/* SPDX-License-Identifier: GPL-3.0-only */
/**
 * IR0 Kernel — Core system software
 * Copyright (C) 2025  Iván Rodriguez
 *
 * This file is part of the IR0 Operating System.
 * Distributed under the terms of the GNU General Public License v3.0.
 * See the LICENSE file in the project root for full license information.
 *
 * File: user_mode.c
 * Description: x86-64 transition to ring 3 (implements switch_to_user declared in <ir0/context.h>)
 */

#include <stdint.h>
#include <config.h>
#include <ir0/vga.h>
#include <ir0/cpu.h>
#include <ir0/oops.h>
#include <ir0/ktm/klog.h>
#include <ir0/task.h>
#include <ir0/tls.h>
#include <ir0/context.h>
#include <ir0/process.h>
#include <ir0/paging.h>
#include <ir0/sched.h>
#include <ir0/tlb.h>
#include <asm/context.h>
#include <ir0/context_backend.h>
#include <ir0/copy_user.h>
#include <ir0/errno.h>
#include <ir0/fpu_backend.h>

#define USER_CANON_MIN 0x00400000ULL
#define USER_CANON_MAX 0x00007FFFFFFFFFFFULL
#define MSR_IA32_FS_BASE 0xC0000100U
/* In the kernel, after SWAPGS: the user GS base. */
#define MSR_IA32_KERNEL_GS_BASE 0xC0000102U
/* asm/prctl.h */
#define ARCH_SET_GS 0x1001
#define ARCH_GET_GS 0x1004

/* The task the CPU is in: IA32_KERNEL_GS_BASE too, for the next SWAPGS. */
static void user_gs_base_set(task_t *t, uint64_t base)
{
    t->arch.user_gs_base = base;
#if !MINGW_BUILD
    __asm__ volatile("wrmsr" : : "c"(MSR_IA32_KERNEL_GS_BASE),
                     "a"((uint32_t)base), "d"((uint32_t)(base >> 32)) : "memory");
#endif
}

static int arch_user_va_canonical(uint64_t va)
{
    return va >= USER_CANON_MIN && va <= USER_CANON_MAX;
}

static void arch_audit_iret_frame(const task_t *task)
{
    klog_debug_fmt("WAIT", "[WAIT_EXIT_AUDIT][IRET_CHECK] rip=%llx rsp=%llx cs=%llx ss=%llx rflags=%llx", (unsigned long long)(task->arch.rip), (unsigned long long)(task->arch.rsp), (unsigned long long)((uint64_t)task->arch.cs), (unsigned long long)((uint64_t)task->arch.ss), (unsigned long long)(task->arch.rflags));

    if ((task->arch.cs & 0xFFFFU) != (uint16_t)USER_CODE_SEL ||
        (task->arch.ss & 0xFFFFU) != (uint16_t)USER_DATA_SEL)
    {
        klog_debug("WAIT", "CLASSIFY PARENT_IRET_FRAME_BAD_CS_SS");
        panic("switch_to_user_task: invalid CS/SS for ring3 iretq");
    }
    if (!arch_user_va_canonical(task->arch.rip))
    {
        klog_debug("WAIT", "CLASSIFY PARENT_IRET_FRAME_BAD_RIP");
        panic("switch_to_user_task: invalid RIP for ring3 iretq");
    }
    if (!arch_user_va_canonical(task->arch.rsp))
    {
        klog_debug("WAIT", "CLASSIFY PARENT_IRET_FRAME_BAD_RSP");
        panic("switch_to_user_task: invalid RSP for ring3 iretq");
    }
    klog_debug("WAIT", "CLASSIFY RETURN_TO_PARENT_OK");
}

/*
 * Detect MinGW-w64 cross-compilation
 */
#if defined(__MINGW32__) || defined(__MINGW64__) || defined(_WIN32)
    #define MINGW_BUILD 1
#else
    #define MINGW_BUILD 0
#endif

#if !MINGW_BUILD
#endif

void switch_to_user(uintptr_t entry, uintptr_t stack_top)
{
#if MINGW_BUILD
    (void)entry;
    (void)stack_top;
    panic("switch_to_user not supported in Windows build");
#else
    uintptr_t uentry = (uintptr_t)entry;
    uintptr_t ursp = (uintptr_t)stack_top;
    uint64_t fsbase = process_get_current() ? process_tls_get(process_get_current()) : 0;

    /*
     * exec/vfork may have rebound mm after the last context switch.
     * first_switch_to() already activates; this path must too.
     */
    if (process_get_current() && process_mm_root(process_get_current()))
	    paging_activate_address_space(
		    (uintptr_t)process_mm_root(process_get_current()));

    /*
     * iretq to user code with user DS/ES; RFLAGS_IF set so device IRQs work.
     *
     * Do NOT load FS/GS with USER_DATA_SEL: on x86-64 that reloads the
     * hidden segment base from the GDT (typically 0) and clobbers the
     * IA32_FS_BASE MSR used for TLS. Install FS base via WRMSR instead
     * (same contract as switch_to_user_task_asm / arch_prctl).
     */
    __asm__ volatile(
        "cli\n"
        "mov %[udsel], %%eax\n"
        "mov %%ax, %%ds\n"
        "mov %%ax, %%es\n"
        /*
         * Null FS selector; its MSR base is installed below. GS is never
         * reloaded: it is null since boot, and a load would clear the
         * kernel's per-CPU GS base (arch/x86-64/sources/percpu.c).
         */
        "xor %%eax, %%eax\n"
        "mov %%ax, %%fs\n"
        :
        : [udsel] "i"(USER_DATA_SEL)
        : "rax", "memory");
    /* WRMSR after selector load — loading FS/GS zeros the hidden base. */
    tls_set_base(fsbase);
    if (process_get_current())
        user_gs_base_set(&process_get_current()->task,
                         process_get_current()->task.arch.user_gs_base);
    __asm__ volatile(
        "pushq %[udsel64]\n"
        "pushq %0\n"
        "pushfq\n"
        "pop %%rax\n"
        "or %[rflags_if], %%rax\n"
        "push %%rax\n"
        "pushq %[ucsel64]\n"
        "pushq %1\n"
        "swapgs\n"	/* user GS base in for ring 3 */
        "iretq\n"
        :
        : "r"(ursp), "r"(uentry),
          [udsel64] "i"((uint64_t)USER_DATA_SEL),
          [rflags_if] "i"(RFLAGS_IF), [ucsel64] "i"((uint64_t)USER_CODE_SEL)
        : "rax", "memory");

    panic("Returned from user mode unexpectedly");
#endif
}

void switch_to_user_task(const task_t *task)
{
#if MINGW_BUILD
    (void)task;
    panic("switch_to_user_task not supported in Windows build");
#else
    if (!task)
        panic("switch_to_user_task: null task");

    if (process_get_current() && process_mm_root(process_get_current()))
	    paging_activate_address_space(
		    (uintptr_t)process_mm_root(process_get_current()));

    arch_audit_iret_frame(task);
    /*
     * The user state loads with interrupts masked, as on the syscall exit:
     * a task entered from schedule_tail() or a syscall runs here with IRQs
     * on, and iretq sets IF from the frame.
     */
    disable_interrupts();
    switch_to_user_task_asm(task);
    panic("Returned from switch_to_user_task unexpectedly");
#endif
}

void first_switch_to(struct process *next)
{
	process_t *p = (process_t *)next;

	if (!p)
		panic("first_switch_to: null process");
	fpu_switch(NULL, &p->task);
	/* Nothing ran on this CPU before: finish the switch from boot. */
	schedule_tail(NULL);

#if MINGW_BUILD
	(void)p;
	panic("first_switch_to not supported in Windows build");
#else
	if (p->mode == KERNEL_MODE)
	{
		uint64_t kds = KERNEL_DATA_SEL;
		uint64_t kcs = KERNEL_CODE_SEL;

		paging_activate_address_space((uintptr_t)process_mm_root(p));
		__asm__ volatile(
			"cli\n"
			"mov %w[ds], %%ds\n"
			"mov %w[ds], %%es\n"
			"mov %w[ds], %%fs\n"
			/* GS is not reloaded: that would clear the per-CPU base. */
			"pushq %[ds]\n"
			"pushq %[rsp_val]\n"
			"pushq %[rflags]\n"
			"pushq %[cs_val]\n"
			"pushq %[rip_val]\n"
			"iretq\n"
			:
			: [rsp_val] "r"(p->task.arch.rsp),
			  [rflags] "r"((uint64_t)RFLAGS_IF),
			  [rip_val] "r"(p->task.arch.rip),
			  [ds] "r"(kds),
			  [cs_val] "r"(kcs)
			: "memory"
		);
	}
	else
	{
		paging_activate_address_space((uintptr_t)process_mm_root(p));
		switch_to_user((uintptr_t)p->task.arch.rip,
				    (uintptr_t)p->task.arch.rsp);
	}
	panic("Returned from first_switch_to unexpectedly");
#endif
}


void tls_set_base(uint64_t base)
{
#if MINGW_BUILD
    (void)base;
#else
    uint32_t lo = (uint32_t)(base & 0xFFFFFFFFU);
    uint32_t hi = (uint32_t)(base >> 32);

    __asm__ volatile("wrmsr" : : "c"(MSR_IA32_FS_BASE), "a"(lo), "d"(hi) : "memory");
#endif
}


/* Linux do_arch_prctl_64() ARCH_SET_GS / ARCH_GET_GS. */
int64_t tls_arch_prctl(struct task *t, int code, unsigned long addr)
{
    uint64_t base;

    switch (code)
    {
    case ARCH_SET_GS:
        if (addr >= USER_CANON_MAX)
            return -EPERM;
        user_gs_base_set(t, addr);
        return 0;
    case ARCH_GET_GS:
        base = t->arch.user_gs_base;
        return copy_to_user((void *)(uintptr_t)addr, &base, sizeof(base)) ? -EFAULT : 0;
    default:
        return -EINVAL;
    }
}

/* Linux start_thread_common(): a new image starts with GS base 0. */
void tls_flush_thread(struct task *t)
{
    user_gs_base_set(t, 0);
}

