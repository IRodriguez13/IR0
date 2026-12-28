/* SPDX-License-Identifier: GPL-3.0-only */
#pragma once

/*
 * IDT vectors outside the legacy PIC range 32-47 (Linux
 * arch/x86/include/asm/irq_vectors.h). The local APIC delivers them to
 * the CPU that owns the timer.
 */
/*
 * Message-signalled interrupts (MSI/MSI-X): vectors IR0 hands out to
 * devices that raise their own, IRQ number = vector - 32 like the PIC's.
 */
#define X86_FIRST_MSI_VECTOR	0x30
#define X86_NR_MSI_VECTORS	32
#define IA32_SYSCALL_VECTOR	0x80	/* int $0x80, of ring 3 */
#define LOCAL_TIMER_VECTOR	0xec
#define CALL_FUNCTION_VECTOR	0xfc
#define RESCHEDULE_VECTOR	0xfd
#define SPURIOUS_APIC_VECTOR	0xff
