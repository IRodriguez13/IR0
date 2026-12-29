/* SPDX-License-Identifier: GPL-3.0-only */
/*
 * x86-64 half of AP bring-up (Linux arch/x86/kernel/smpboot.c,
 * acpi/boot.c): enumerate local APICs from the ACPI MADT, start each AP
 * with INIT-SIPI-SIPI through a real-mode trampoline below 1 MiB, and set
 * the AP up (GDT, TSS, IDT, SSE, per-CPU GS base) before the generic
 * secondary_start_kernel().
 */

#include "gdt.h"
#include "tss.h"
#include <asm/apic.h>
#include <asm/irq_vectors.h>
#include <asm/setup.h>
#include <interrupt/idt.h>
#include <ir0/acpi_pm.h>
#include <ir0/cpu.h>
#include <ir0/errno.h>
#include <ir0/fpu_backend.h>
#include <ir0/ktm/klog.h>
#include <ir0/page.h>
#include <ir0/paging.h>
#include <ir0/percpu.h>
#include <ir0/process.h>
#include <ir0/smp.h>
#include <ir0/tlb.h>
#include <config.h>
#include <string.h>

/* Must match SMP_TRAMPOLINE_BASE in asm/boot/smp_trampoline.asm. */
#define SMP_TRAMPOLINE_BASE	0x8000U

/* Layout of the parameter block at smp_trampoline_params. */
struct x86_trampoline_params
{
	uint64_t cr3;
	uint64_t stack;
	uint64_t entry;
	uint32_t cpu;
	uint32_t pad;
};

extern const uint8_t smp_trampoline_start[];
extern const uint8_t smp_trampoline_end[];
extern const uint8_t smp_trampoline_params[];

/* ACPI MADT ("APIC"): header, then variable-length entries. */
struct acpi_madt
{
	char signature[4];
	uint32_t length;
	uint8_t revision;
	uint8_t checksum;
	char oem_id[6];
	char oem_table_id[8];
	uint32_t oem_revision;
	uint32_t creator_id;
	uint32_t creator_revision;
	uint32_t lapic_address;
	uint32_t flags;
} __attribute__((packed));

#define MADT_TYPE_LAPIC		0U
#define MADT_TYPE_X2APIC	9U
#define MADT_LAPIC_ENABLED	1U
/* xAPIC IPIs carry an 8-bit destination; 0xFF is broadcast. */
#define XAPIC_MAX_ID		0xFEU

/* Local APIC id of each logical CPU (Linux x86_cpu_to_apicid). */
static uint32_t cpu_apicid[NR_CPUS];

uint32_t x86_cpu_to_apicid(unsigned int cpu)
{
	return cpu < NR_CPUS ? cpu_apicid[cpu] : cpu_apicid[0];
}

/*
 * Next logical id for an enabled APIC that is not the boot CPU's. A CPU
 * the firmware lists but IR0 cannot drive is logged, never dropped
 * silently (Linux "APIC: NR_CPUS/possible_cpus limit ... reached").
 */
static void smp_add_apic(uint32_t apicid, uint32_t flags, uint32_t boot_id,
			 unsigned int *next)
{
	if (!(flags & MADT_LAPIC_ENABLED) || apicid == boot_id)
		return;
	if (apicid > XAPIC_MAX_ID)
	{
		klog_warn_fmt("SMP", "APIC id 0x%x needs x2APIC: CPU ignored",
			      apicid);
		return;
	}
	if (*next >= NR_CPUS)
	{
		klog_warn_fmt("SMP", "APIC id 0x%x over NR_CPUS=%u: CPU ignored",
			      apicid, (unsigned int)NR_CPUS);
		return;
	}
	cpu_apicid[*next] = apicid;
	set_cpu_possible(*next);
	set_cpu_present(*next);
	(*next)++;
}

void smp_prepare_cpus(void)
{
	const struct acpi_madt *madt = acpi_table_find("APIC");
	uint32_t boot_id = apic_read_id();
	unsigned int next = 1;
	const uint8_t *p;
	const uint8_t *end;

	cpu_apicid[0] = boot_id;
	if (!madt)
	{
		klog_warn("SMP", "no ACPI MADT: one CPU");
		return;
	}
	p = (const uint8_t *)(madt + 1);
	end = (const uint8_t *)madt + madt->length;
	while (p + 2 <= end && p[1] >= 2 && p + p[1] <= end)
	{
		uint32_t apicid;
		uint32_t flags;

		if (p[0] == MADT_TYPE_LAPIC && p[1] >= 8)
		{
			apicid = p[3];
			memcpy(&flags, p + 4, sizeof(flags));
			smp_add_apic(apicid, flags, boot_id, &next);
		}
		else if (p[0] == MADT_TYPE_X2APIC && p[1] >= 16)
		{
			memcpy(&apicid, p + 4, sizeof(apicid));
			memcpy(&flags, p + 8, sizeof(flags));
			smp_add_apic(apicid, flags, boot_id, &next);
		}
		p += p[1];
	}
	if (next == 1)
		return;
	/* The PIT may be ticking the boot CPU, whose APIC is then still off. */
	apic_enable();
	if (apic_timer_calibrate() != 0)
		klog_warn("SMP", "APIC timer calibration failed");
}

/*
 * First C code on the AP: the trampoline's stack is its idle task's, and
 * the kernel root replaces the trampoline's, which maps low memory. The
 * per-CPU area goes in right after the GDT reload clears GS, before any
 * code that may log or take a lock (both read it).
 */
static void __attribute__((noreturn)) x86_secondary_entry(unsigned int cpu)
{
	mm_activate(paging_kernel_address_space());
	gdt_load_secondary(cpu);
	percpu_init_secondary(cpu);
	idt_load64();
	x2apic_setup();
	x86_cpu_enable_sse();
	x86_cpu_init_pat();
	fpu_init();
	/* STAR, LSTAR, SFMASK and EFER.SCE are this CPU's own. */
	syscall_init();
	secondary_start_kernel();
}

int __cpu_up(unsigned int cpu, struct process *idle)
{
	size_t size = (size_t)(smp_trampoline_end - smp_trampoline_start);
	uint8_t *tramp = phys_to_virt(SMP_TRAMPOLINE_BASE);
	struct x86_trampoline_params *params;
	uintptr_t cr3 = x86_trampoline_root();

	if (cpu == 0 || cpu >= NR_CPUS || !idle)
		return -EINVAL;
	/* The trampoline loads CR3 in 32-bit mode. */
	if ((uint64_t)cr3 >= UINT64_C(0x100000000))
		return -EINVAL;
	tss_init_cpu(cpu, idle->kstack_top);
	memcpy(tramp, smp_trampoline_start, size);
	params = (struct x86_trampoline_params *)(void *)
		(tramp + (smp_trampoline_params - smp_trampoline_start));
	params->cr3 = cr3;
	params->stack = idle->kstack_top;
	params->entry = (uint64_t)(uintptr_t)x86_secondary_entry;
	params->cpu = cpu;
	smp_mb();
	return apic_wakeup_secondary(cpu_apicid[cpu], SMP_TRAMPOLINE_BASE);
}

void cpu_local_timer_init(void)
{
	if (apic_setup_local_timer() != 0)
		klog_warn("SMP", "AP local APIC timer not started");
}

void send_reschedule_ipi(unsigned int cpu)
{
	apic_send_vector(cpu_apicid[cpu], RESCHEDULE_VECTOR);
}

void send_call_function_ipi_mask(uint64_t mask)
{
	unsigned int cpu;

	for (cpu = 0; cpu < NR_CPUS; cpu++)
	{
		if (mask & ((uint64_t)1 << cpu))
			apic_send_vector(cpu_apicid[cpu], CALL_FUNCTION_VECTOR);
	}
}
