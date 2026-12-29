/* SPDX-License-Identifier: GPL-3.0-only */
#pragma once

#include <stdint.h>

/*
 * Local APIC, by MMIO or as an x2APIC, the subset SMP bring-up needs (Linux
 * arch/x86/kernel/apic/apic.c). The boot CPU's APIC keeps its firmware
 * setup, so the 8259 PIC still delivers device IRQs through LINT0.
 */
uint32_t apic_read_id(void);
/* This CPU: the mode the boot CPU chose, before anything uses its APIC. */
void x2apic_setup(void);
void apic_eoi(void);
/* Linux wakeup_secondary_cpu_via_init(): INIT, then SIPI twice. */
int apic_wakeup_secondary(uint32_t apicid, uintptr_t start_phys);
/* This CPU: software-enable its APIC, which IPIs need. */
void apic_enable(void);
/* Raise @vector on the CPU with that APIC id. */
void apic_send_vector(uint32_t apicid, uint8_t vector);
/* Local APIC id of logical CPU @cpu (Linux x86_cpu_to_apicid). */
uint32_t x86_cpu_to_apicid(unsigned int cpu);
/* Boot CPU, IRQs on: measure the APIC timer against the system clock. */
int apic_timer_calibrate(void);
/* This CPU: enable its APIC and a periodic LOCAL_TIMER_VECTOR tick. */
int apic_setup_local_timer(void);
/* LOCAL_TIMER_VECTOR handler, called by the IRQ entry. */
void apic_timer_interrupt(void);
