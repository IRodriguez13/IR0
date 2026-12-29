/* SPDX-License-Identifier: GPL-3.0-only */
/**
 * IR0 Kernel — Core system software
 * Copyright (C) 2025  Iván Rodriguez
 *
 * This file is part of the IR0 Operating System.
 * Distributed under the terms of the GNU General Public License v3.0.
 * See the LICENSE file in the project root for full license information.
 *
 * File: interface.c
 * Description: x86-64 implementation of the portable architecture interface.
 */

#include <ir0/cpu.h>
#include <ir0/delay.h>
#include <ir0/early_clock.h>
#include <ir0/oops.h>
#include <ir0/oops_port.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>
#include <config.h>
#include <asm/processor-flags.h>
#include <ir0/irq.h>
#include <asm/io.h>
#include <asm/msr.h>
#include <asm/processor.h>
#include <asm/segment.h>
#include <asm/debugreg.h>

// Detect MinGW-w64 cross-compilation
#if defined(__MINGW32__) || defined(__MINGW64__) || defined(_WIN32)
    #define MINGW_BUILD 1
#else
    #define MINGW_BUILD 0
#endif

// Implementaciones específicas de arquitectura
void enable_interrupts(void)
{
    #if MINGW_BUILD
        __asm__ __volatile__("sti" ::: "memory");
    #else
        __asm__ volatile("sti");
    #endif
}

void disable_interrupts(void)
{
    #if MINGW_BUILD
        __asm__ __volatile__("cli" ::: "memory");
    #else
        __asm__ volatile("cli");
    #endif
}

uint8_t inb(uint16_t port)
{
    uint8_t result;
    #if MINGW_BUILD
        __asm__ __volatile__("inb %1, %0" : "=a"(result) : "Nd"(port) : "memory");
    #else
        asm volatile("inb %1, %0" : "=a"(result) : "Nd"(port));
    #endif
    return result;
}

uintptr_t read_fault_address(void)
{
    #if MINGW_BUILD
        // MinGW-w64 requires explicit 64-bit register constraint
        uint64_t addr64;
        __asm__ __volatile__("mov %%cr2, %q0" : "=r"(addr64) : : "memory");
        return (uintptr_t)addr64;
    #else
        uintptr_t addr;
        asm volatile("mov %%cr2, %0" : "=r"(addr));
        return addr;
    #endif
}

const char *get_arch_name(void)
{
    return "x86-64 (amd64)";
}

/* uname(2) machine field — short Linux-style ISA token. */
const char *get_arch_uname_machine(void)
{
    return "x86_64";
}

const char *boot_entry_name(void)
{
	return "x86_64 bootstrap entry";
}

int early_clock_available(void)
{
	return 1;
}

uint64_t early_clock_read(void)
{
	return timer_read();
}

void outb(uint16_t port, uint8_t value)
{
    #if MINGW_BUILD
        __asm__ __volatile__("outb %0, %1" : : "a"(value), "Nd"(port) : "memory");
    #else
        asm volatile("outb %0, %1" : : "a"(value), "Nd"(port));
    #endif
}

void io_wait(void)
{
	outb(0x80, 0);
}

/*
 * No calibrated TSC yet: an I/O cycle on the unused POST port takes about a
 * microsecond on ISA-compatible hardware (Linux slow_down_io). Emulators
 * may retire it faster; callers only need a short bounded delay.
 */
uint16_t inw(uint16_t port)
{
	uint16_t ret;

	__asm__ volatile("inw %1, %0" : "=a"(ret) : "Nd"(port));
	return ret;
}

void outw(uint16_t port, uint16_t value)
{
	__asm__ volatile("outw %0, %1" : : "a"(value), "Nd"(port));
}

void insw(uint16_t port, void *buf, unsigned long count)
{
	__asm__ volatile("rep insw" : "+D"(buf), "+c"(count) : "d"(port) : "memory");
}

void outsw(uint16_t port, const void *buf, unsigned long count)
{
	__asm__ volatile("rep outsw" : "+S"(buf), "+c"(count) : "d"(port) : "memory");
}

uint32_t inl(uint16_t port)
{
	uint32_t ret;

	__asm__ volatile("inl %1, %0" : "=a"(ret) : "Nd"(port));
	return ret;
}

void outl(uint16_t port, uint32_t value)
{
	__asm__ volatile("outl %0, %1" : : "a"(value), "Nd"(port));
}

void smp_mb(void)
{
	__asm__ volatile("mfence" ::: "memory");
}

void mb(void)
{
	__asm__ volatile("mfence" ::: "memory");
}

void cpu_sync(void)
{
	__asm__ volatile("" ::: "memory");
}

uint64_t rdmsr(uint32_t msr)
{
	uint32_t lo, hi;

	__asm__ volatile("rdmsr" : "=a"(lo), "=d"(hi) : "c"(msr));
	return ((uint64_t)hi << 32) | lo;
}

void wrmsr(uint32_t msr, uint64_t value)
{
	uint32_t lo = (uint32_t)value;
	uint32_t hi = (uint32_t)(value >> 32);

	__asm__ volatile("wrmsr" : : "c"(msr), "a"(lo), "d"(hi) : "memory");
}

void cpuid(uint32_t leaf, uint32_t *eax, uint32_t *ebx, uint32_t *ecx,
	   uint32_t *edx)
{
	uint32_t a, b, c, d;

	__asm__ volatile("cpuid"
			 : "=a"(a), "=b"(b), "=c"(c), "=d"(d)
			 : "a"(leaf));
	if (eax)
		*eax = a;
	if (ebx)
		*ebx = b;
	if (ecx)
		*ecx = c;
	if (edx)
		*edx = d;
}

int cpu_has_debug_registers(void)
{
	return 1;
}

void debug_reg_write(unsigned int regno, uint64_t value)
{
	switch (regno)
	{
	case 0:
		__asm__ volatile("mov %0, %%dr0" :: "r"(value));
		break;
	case 1:
		__asm__ volatile("mov %0, %%dr1" :: "r"(value));
		break;
	case 2:
		__asm__ volatile("mov %0, %%dr2" :: "r"(value));
		break;
	case 3:
		__asm__ volatile("mov %0, %%dr3" :: "r"(value));
		break;
	case 6:
		__asm__ volatile("mov %0, %%dr6" :: "r"(value));
		break;
	case 7:
		__asm__ volatile("mov %0, %%dr7" :: "r"(value));
		break;
	default:
		break;
	}
}

uint64_t debug_reg_read(unsigned int regno)
{
	uint64_t v = 0;

	switch (regno)
	{
	case 6:
		__asm__ volatile("mov %%dr6, %0" : "=r"(v));
		break;
	case 7:
		__asm__ volatile("mov %%dr7, %0" : "=r"(v));
		break;
	default:
		break;
	}
	return v;
}

void cpu_sleep(void)
{
	__asm__ volatile("hlt" ::: "memory");
}

/*
 * Linux x86 default_idle(): STI's one-instruction shadow holds the
 * interrupt until HLT has started, so a wakeup that arrives after the
 * caller's last check wakes this HLT instead of being lost.
 */
void cpu_idle(void)
{
	__asm__ volatile("sti; hlt" ::: "memory");
}

/**
 * Architecture-specific early initialization wrapper
 * Calls the appropriate architecture implementation
 */
void early_init(void)
{
    /* x86-64 specific early init */
    extern void early_init_x86_64(void);
    early_init_x86_64();
}

void ir0_boot_port_unmask_irqs(void)
{
	/*
	 * The timer line and the cascade to the second PIC. Device lines are
	 * opened by their drivers' irq_request(), once the device is ready.
	 */
	irq_unmask_line(0);
	irq_unmask_line(2);
}

void syscall_init(void)
{
    /*
     * MSR LSTAR: syscall insn → syscall_insn_entry_asm (Linux syscall ABI),
     * the only syscall entry. Vector 0x80 keeps the kernel-only default
     * gate, so int $0x80 from userspace is #GP → SIGSEGV, as on a Linux
     * x86-64 kernel without IA32 emulation.
     */
    extern void syscall_insn_entry_asm(void);
    extern void syscall32_ignore_asm(void);

    {
        /*
         * SYSCALL loads CS from STAR[47:32] and SS from the slot after it.
         * SYSRET counts from STAR[63:48]: +0 for 32-bit code, +16 for
         * 64-bit, SS at +8 (asm/segment.h).
         */
        uint64_t star = ((uint64_t)KERNEL_CODE_SEL << 32) |
                        ((uint64_t)USER32_CODE_SEL << 48);
        uint64_t lstar = (uint64_t)(uintptr_t)syscall_insn_entry_asm;
        /*
         * Linux idt_syscall_init(): nothing of the user's flags reaches the
         * kernel. TF would trap in it, NT makes its IRETQ fault, DF turns
         * every string copy around.
         */
        uint64_t sfmask = X86_EFLAGS_CF | X86_EFLAGS_PF | X86_EFLAGS_AF |
                          X86_EFLAGS_ZF | X86_EFLAGS_SF | X86_EFLAGS_TF |
                          X86_EFLAGS_IF | X86_EFLAGS_DF | X86_EFLAGS_OF |
                          X86_EFLAGS_IOPL | X86_EFLAGS_NT | X86_EFLAGS_RF |
                          X86_EFLAGS_AC | X86_EFLAGS_ID;
        uint32_t efer_lo;
        uint32_t efer_hi;

        /*
         * IA32_EFER.SCE: required for the syscall instruction (every user
         * syscall). Boot only enables LME+NXE; enable SCE when syscalls init.
         */
        __asm__ volatile("rdmsr" : "=a"(efer_lo), "=d"(efer_hi) : "c"(0xC0000080U));
        efer_lo |= 1U;
        __asm__ volatile("wrmsr" : : "c"(0xC0000080U), "a"(efer_lo), "d"(efer_hi) : "memory");

        __asm__ volatile("wrmsr" : : "c"(0xC0000081U), "a"((uint32_t)star), "d"((uint32_t)(star >> 32)) : "memory");
        __asm__ volatile("wrmsr" : : "c"(0xC0000082U), "a"((uint32_t)lstar), "d"((uint32_t)(lstar >> 32)) : "memory");
        /*
         * The 32-bit system call instructions. AMD takes SYSCALL of 32-bit
         * code to CSTAR, which must not stay 0: it would run in ring 0
         * there. SYSENTER faults with a null CS.
         */
        wrmsr(0xC0000083U, (uint64_t)(uintptr_t)syscall32_ignore_asm);
        wrmsr(0x174U, 0);
        wrmsr(0x175U, 0);
        wrmsr(0x176U, 0);
        __asm__ volatile("wrmsr" : : "c"(0xC0000084U), "a"((uint32_t)sfmask), "d"((uint32_t)(sfmask >> 32)) : "memory");
    }
}

// ===============================================================================
// FUNCIONES DE DIVISIÓN 64-BIT (para resolver referencias indefinidas)
// ===============================================================================

// Implementación simple de división unsigned 64-bit
uint64_t __udivdi3(uint64_t a, uint64_t b)
{
    if (b == 0)
    {
        // División por cero - en un kernel real esto debería panic
        panic("Prohibidísimo dividir por cero. Division by zero detected.");
        return 0;
    }

    uint64_t result = 0;
    uint64_t remainder = 0;

    // Algoritmo de división simple
    for (int i = 63; i >= 0; i--)
    {
        remainder = (remainder << 1) | ((a >> i) & 1);
        if (remainder >= b)
        {
            remainder -= b;
            result |= (1ULL << i);
        }
    }

    return result;
}
