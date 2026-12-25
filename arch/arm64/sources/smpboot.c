/* SPDX-License-Identifier: GPL-3.0-only */
/*
 * ARM64 half of AP bring-up (Linux arch/arm64/kernel/smp.c, psci.c):
 * the APs are the enabled /cpus nodes of the device tree, started with
 * PSCI CPU_ON over the conduit the tree names (QEMU virt: HVC, Raspberry
 * Pi 5 TF-A: SMC). secondary_entry (entry.S) turns the MMU on with the
 * kernel's tables; the C entry below installs the vectors, FP/SIMD and the
 * per-CPU area before the generic secondary_start_kernel().
 */

#include "exc_early.h"
#include "irq_backend.h"
#include "mmu.h"
#include "timer.h"
#include <arm64_board.h>
#include <ir0/cpu.h>
#include <ir0/errno.h>
#include <ir0/fpu_backend.h>
#include <ir0/ktm/klog.h>
#include <ir0/page.h>
#include <ir0/percpu.h>
#include <ir0/process.h>
#include <ir0/smp.h>
#include <config.h>

#define PSCI_0_2_FN_PSCI_VERSION	0x84000000UL
#define PSCI_0_2_FN64_CPU_ON	0xC4000003UL
/* Affinity fields of MPIDR_EL1 (Linux MPIDR_HWID_BITMASK). */
#define MPIDR_HWID_MASK		0xff00ffffffUL

/* Read by secondary_entry with the MMU off: keep the layout in step. */
struct arm64_secondary_boot
{
	uint64_t ttbr0;
	uint64_t ttbr1;
	uint64_t stack;
	uint64_t entry;
	uint32_t cpu;
	uint32_t pad;
};

extern char secondary_entry[];
extern uint64_t swapper_pg_dir[];

/* One AP starts at a time (smp_init() waits for each), so one block. */
static struct arm64_secondary_boot secondary_boot __attribute__((aligned(64)));
/* MPIDR affinity of each logical CPU (Linux cpu_logical_map). */
static uint64_t cpu_mpidr[NR_CPUS];

static uint64_t read_mpidr(void)
{
	uint64_t mpidr;

	__asm__ volatile("mrs %0, mpidr_el1" : "=r"(mpidr));
	return mpidr & MPIDR_HWID_MASK;
}

void smp_prepare_cpus(void)
{
	const struct arm64_board_boot_info *boot = arm64_board_boot_info();
	uint64_t self = read_mpidr();
	unsigned int next = 1;
	int64_t version;
	uint32_t i;

	cpu_mpidr[0] = self;
	if (!boot)
		return;
	version = arm64_psci_call(PSCI_0_2_FN_PSCI_VERSION, 0, 0, 0,
				  ARM64_PSCI_CONDUIT_UNKNOWN);
	if (version < 0)
	{
		klog_warn("SMP", "no PSCI firmware: one CPU");
		return;
	}
	if (arm64_irq_backend_ipi_init() != 0)
	{
		klog_warn("SMP", "interrupt controller without IPIs: one CPU");
		return;
	}
	klog_info_fmt("SMP", "PSCIv%u.%u detected; %u CPUs in the device tree",
		      (unsigned)((uint64_t)version >> 16),
		      (unsigned)((uint64_t)version & 0xffffU),
		      (unsigned)boot->cpu_mpidr_count);
	if (boot->cpu_count > boot->cpu_mpidr_count)
		klog_warn_fmt("SMP", "%u device-tree CPUs unusable (disabled, no reg or over %u)",
			      (unsigned)(boot->cpu_count - boot->cpu_mpidr_count),
			      (unsigned)ARM64_BOARD_MAX_CPUS);
	for (i = 0; i < boot->cpu_mpidr_count; i++)
	{
		uint64_t mpidr = boot->cpu_mpidr[i] & MPIDR_HWID_MASK;

		if (mpidr == self)
			continue;
		if (next >= NR_CPUS)
		{
			klog_warn_fmt("SMP", "MPIDR 0x%llx over NR_CPUS=%u: CPU ignored",
				      (unsigned long long)mpidr,
				      (unsigned int)NR_CPUS);
			continue;
		}
		cpu_mpidr[next] = mpidr;
		set_cpu_possible(next);
		set_cpu_present(next);
		next++;
	}
}

/*
 * First C code on the AP: MMU on, stack is its idle task's. The per-CPU
 * area goes in first: logging and locks read it.
 */
static void __attribute__((noreturn)) arm64_secondary_start(unsigned int cpu)
{
	percpu_init_secondary(cpu);
	(void)arm64_vbar_early_install();
	fpu_init();
	secondary_start_kernel();
}

/* The AP reads the block with its caches off: clean it to memory. */
static void clean_to_poc(const void *start, size_t size)
{
	uintptr_t line = (uintptr_t)start & ~(uintptr_t)63U;
	uintptr_t end = (uintptr_t)start + size;

	for (; line < end; line += 64U)
		__asm__ volatile("dc cvac, %0" :: "r"(line) : "memory");
	__asm__ volatile("dsb sy" ::: "memory");
}

int __cpu_up(unsigned int cpu, struct process *idle)
{
	int64_t ret;

	if (cpu == 0 || cpu >= NR_CPUS || !idle)
		return -EINVAL;
	secondary_boot.ttbr0 = arm64_mmu_kernel_root();
	secondary_boot.ttbr1 = virt_to_phys(swapper_pg_dir);
	secondary_boot.stack = idle->kstack_top;
	secondary_boot.entry = (uint64_t)(uintptr_t)arm64_secondary_start;
	secondary_boot.cpu = cpu;
	clean_to_poc(&secondary_boot, sizeof(secondary_boot));
	ret = arm64_psci_call(PSCI_0_2_FN64_CPU_ON, cpu_mpidr[cpu],
			      virt_to_phys(secondary_entry),
			      virt_to_phys(&secondary_boot),
			      ARM64_PSCI_CONDUIT_UNKNOWN);
	if (ret != ARM64_PSCI_RET_SUCCESS)
	{
		klog_warn_fmt("SMP", "PSCI CPU_ON cpu%u mpidr=%llx: %lld", cpu,
			      (unsigned long long)cpu_mpidr[cpu], (long long)ret);
		return -EIO;
	}
	return 0;
}

/* The generic timer's PPI is banked: open it on this CPU and arm it. */
void cpu_local_timer_init(void)
{
	if (arm64_irq_backend_cpu_init() != 0)
	{
		klog_warn("SMP", "AP interrupt controller interface not set up");
		return;
	}
	arch_counter_set_user_access();
	arch_timer_periodic_arm();
}

void send_reschedule_ipi(unsigned int cpu)
{
	arm64_irq_backend_send_ipi((uint64_t)1 << cpu, ARM64_IPI_RESCHEDULE);
}

void send_call_function_ipi_mask(uint64_t mask)
{
	arm64_irq_backend_send_ipi(mask, ARM64_IPI_CALL_FUNC);
}

int arm64_handle_ipi(uint32_t irq)
{
	if (!CONFIG_SMP)
		return 0;
	if (irq == ARM64_IPI_RESCHEDULE)
		scheduler_ipi();
	else if (irq == ARM64_IPI_CALL_FUNC)
		generic_smp_call_function_interrupt();
	else
		return 0;
	return 1;
}
