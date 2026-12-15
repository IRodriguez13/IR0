/* SPDX-License-Identifier: GPL-3.0-only */
/*
 * x86-64 per-CPU register: the GS base, as in Linux. In the kernel
 * IA32_GS_BASE holds this CPU's struct ir0_cpu_local and
 * IA32_KERNEL_GS_BASE the user GS base; every user<->kernel transition
 * (syscall entry/exit, interrupt from or to ring 3, the first entry to
 * user) swaps them with SWAPGS. The kernel never loads the GS selector
 * after boot: on Intel a selector load clears the base.
 */

#include <stddef.h>
#include <asm/msr.h>
#include <ir0/percpu.h>
#include <stdint.h>

#define MSR_GS_BASE		0xC0000101U
#define MSR_KERNEL_GS_BASE	0xC0000102U

/* The area starts with its own address, so one GS-relative load finds it. */
/* asm/entry/syscall_64.asm reads these before it has a stack. */
_Static_assert(offsetof(struct ir0_cpu_local, kernel_stack_top) == 8,
	       "syscall_64.asm CPU_KERNEL_STACK");
_Static_assert(offsetof(struct ir0_cpu_local, entry_scratch) == 16,
	       "syscall_64.asm CPU_ENTRY_SCRATCH");

struct ir0_cpu_local *cpu_local(void)
{
	struct ir0_cpu_local *cpu;

	__asm__ volatile("mov %%gs:0, %0" : "=r"(cpu));
	return cpu;
}

void cpu_local_install(struct ir0_cpu_local *cpu)
{
	wrmsr(MSR_GS_BASE, (uint64_t)(uintptr_t)cpu);
	wrmsr(MSR_KERNEL_GS_BASE, 0);
}
