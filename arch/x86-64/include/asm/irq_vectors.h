/* SPDX-License-Identifier: GPL-3.0-only */
#pragma once

/*
 * IDT vectors outside the legacy PIC range 32-47 (Linux
 * arch/x86/include/asm/irq_vectors.h). The local APIC delivers them to
 * the CPU that owns the timer.
 */
#define LOCAL_TIMER_VECTOR	0xec
#define SPURIOUS_APIC_VECTOR	0xff
