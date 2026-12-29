/* SPDX-License-Identifier: GPL-3.0-only */
/*
 * Local APIC, by its MSRs (x2APIC) or its page of MMIO (Linux arch/x86/kernel/apic/apic.c,
 * smpboot.c): read the id, EOI, wake an AP with INIT-SIPI-SIPI, and a
 * periodic local timer per CPU calibrated once on the boot CPU.
 */

#include <asm/apic.h>
#include <asm/irq_vectors.h>
#include <asm/msr.h>
#include <asm/processor.h>
#include <ir0/clock.h>
#include <ir0/cpu.h>
#include <ir0/delay.h>
#include <ir0/errno.h>
#include <ir0/io.h>
#include <ir0/percpu.h>
#include <ir0/process.h>
#include <ir0/timekeeping.h>
#include <config.h>
#include <stdbool.h>

#define MSR_IA32_APIC_BASE	0x1BU
#define APIC_BASE_EXTD		(1ULL << 10)
#define APIC_BASE_ADDR_MASK	0xFFFFFF000ULL

/* The registers of x2APIC: the MMIO offset, one MSR for every 16 bytes. */
#define MSR_X2APIC(reg)		(0x800U + (reg) / 16U)

#define CPUID_1_ECX_X2APIC	(1U << 21)
#define CPUID_1_ECX_HYPERVISOR	(1U << 31)

#define APIC_ID			0x020
#define APIC_EOI		0x0B0
#define APIC_SPIV		0x0F0
#define APIC_ICR		0x300
#define APIC_ICR2		0x310
#define APIC_LVTT		0x320
#define APIC_TMICT		0x380
#define APIC_TMCCT		0x390
#define APIC_TDCR		0x3E0

#define APIC_SPIV_ENABLE	(1U << 8)
#define APIC_ICR_BUSY		(1U << 12)
#define APIC_ICR_INIT		0x00000500U
#define APIC_ICR_STARTUP	0x00000600U
#define APIC_ICR_LEVEL_ASSERT	0x00004000U
#define APIC_LVT_MASKED		(1U << 16)
#define APIC_TDCR_DIV_16	0x3U

#define APIC_CALIBRATE_MS	10U

static volatile uint32_t *apic_regs;
/* Every CPU is in the mode of the boot CPU. */
static bool x2apic_mode;
/* Timer counts per scheduler tick at divide-by-16, from the boot CPU. */
static uint32_t apic_timer_period;
/* The CPUs whose local timer runs one-shot under clockevent_program(). */
static uint8_t apic_timer_oneshot[NR_CPUS];

/*
 * In a virtual machine each access to the page leaves the guest to decode an
 * instruction, and an MSR is much cheaper. On bare metal x2APIC goes with
 * interrupt remapping, unless the firmware left it on: then the page is gone
 * (Linux try_to_enable_x2apic()).
 */
static bool x2apic_wanted(void)
{
	uint32_t eax;
	uint32_t ebx;
	uint32_t ecx;
	uint32_t edx;

	if (rdmsr(MSR_IA32_APIC_BASE) & APIC_BASE_EXTD)
		return true;
	cpuid(1, &eax, &ebx, &ecx, &edx);
	return (ecx & CPUID_1_ECX_X2APIC) && (ecx & CPUID_1_ECX_HYPERVISOR);
}

void x2apic_setup(void)
{
	uint64_t base = rdmsr(MSR_IA32_APIC_BASE);

	if (x2apic_mode && !(base & APIC_BASE_EXTD))
		wrmsr(MSR_IA32_APIC_BASE, base | APIC_BASE_EXTD);
}

static int apic_map(void)
{
	uintptr_t phys;

	if (apic_regs || x2apic_mode)
		return 0;
	if (x2apic_wanted())
	{
		x2apic_mode = true;
		x2apic_setup();
		return 0;
	}
	phys = (uintptr_t)(rdmsr(MSR_IA32_APIC_BASE) & APIC_BASE_ADDR_MASK);
	apic_regs = ioremap(phys, 0x1000);
	return apic_regs ? 0 : -ENOMEM;
}

static uint32_t apic_read(uint32_t reg)
{
	if (x2apic_mode)
		return (uint32_t)rdmsr(MSR_X2APIC(reg));
	return apic_regs[reg / 4U];
}

static void apic_write(uint32_t reg, uint32_t value)
{
	if (x2apic_mode)
		wrmsr(MSR_X2APIC(reg), value);
	else
		apic_regs[reg / 4U] = value;
}

uint32_t apic_read_id(void)
{
	if (apic_map() != 0)
		return 0;
	return x2apic_mode ? apic_read(APIC_ID) : apic_read(APIC_ID) >> 24;
}

void apic_eoi(void)
{
	apic_write(APIC_EOI, 0);
}

static int apic_icr_wait(void)
{
	unsigned int us;

	/* An x2APIC takes the next one at any time. */
	if (x2apic_mode)
		return 0;
	for (us = 0; us < 1000U; us++)
	{
		if (!(apic_read(APIC_ICR) & APIC_ICR_BUSY))
			return 0;
		udelay(1);
	}
	return -ETIMEDOUT;
}

/*
 * The MSR is one write, that does not wait for the stores before it: what the
 * other CPU is to see goes first (Linux weak_wrmsr_fence()).
 */
static void apic_icr_write(uint32_t apicid, uint32_t low)
{
	if (x2apic_mode)
	{
		__asm__ volatile("mfence; lfence" ::: "memory");
		wrmsr(MSR_X2APIC(APIC_ICR), (uint64_t)apicid << 32 | low);
		return;
	}
	apic_write(APIC_ICR2, apicid << 24);
	apic_write(APIC_ICR, low);
}

static int apic_send_ipi(uint32_t apicid, uint32_t low)
{
	apic_icr_write(apicid, low);
	return apic_icr_wait();
}

void apic_enable(void)
{
	apic_write(APIC_SPIV, APIC_SPIV_ENABLE | SPURIOUS_APIC_VECTOR);
}

/*
 * Linux __default_send_IPI_dest_field(): fixed delivery, physical
 * destination. The two ICR writes of MMIO are one request: an interrupt between
 * them that sent its own IPI would redirect this one.
 */
void apic_send_vector(uint32_t apicid, uint8_t vector)
{
	unsigned long flags = irq_save();

	(void)apic_icr_wait();
	apic_icr_write(apicid, vector);
	irq_restore(flags);
}

int apic_wakeup_secondary(uint32_t apicid, uintptr_t start_phys)
{
	uint32_t vector = (uint32_t)(start_phys >> 12) & 0xFFU;
	int i;

	if (apic_map() != 0)
		return -ENOMEM;
	if (apic_send_ipi(apicid, APIC_ICR_INIT | APIC_ICR_LEVEL_ASSERT) != 0)
		return -EIO;
	udelay(10000);
	for (i = 0; i < 2; i++)
	{
		if (apic_send_ipi(apicid, APIC_ICR_STARTUP | vector) != 0)
			return -EIO;
		udelay(200);
	}
	return 0;
}

/*
 * Count the APIC timer down, masked, across APIC_CALIBRATE_MS of the
 * system clock, starting on a clock edge (Linux calibrate_APIC_clock()).
 */
int apic_timer_calibrate(void)
{
	uint64_t start;
	uint32_t elapsed;

	if (apic_timer_period != 0)
		return 0;
	if (apic_map() != 0)
		return -ENOMEM;
	apic_write(APIC_TDCR, APIC_TDCR_DIV_16);
	apic_write(APIC_LVTT, APIC_LVT_MASKED | LOCAL_TIMER_VECTOR);
	start = clock_get_uptime_milliseconds();
	while (clock_get_uptime_milliseconds() == start)
		;
	start = clock_get_uptime_milliseconds();
	apic_write(APIC_TMICT, 0xFFFFFFFFU);
	while (clock_get_uptime_milliseconds() < start + APIC_CALIBRATE_MS)
		;
	elapsed = 0xFFFFFFFFU - apic_read(APIC_TMCCT);
	apic_write(APIC_TMICT, 0);
	apic_timer_period = (uint32_t)(((uint64_t)elapsed * 1000U) /
				       ((uint64_t)APIC_CALIBRATE_MS *
					CONFIG_TICK_RATE_HZ));
	return apic_timer_period ? 0 : -EIO;
}

/*
 * The local timer interrupt (Linux sysvec_apic_timer_interrupt()): the
 * entry has published the interrupted frame; save a user one for the
 * tick, run the tick and acknowledge.
 */
void apic_timer_interrupt(void)
{
	process_save_user_exception_frame(cpu_local_irq_frame());
	tick_handle_periodic();
	apic_eoi();
}

/*
 * One-shot (Linux lapic_next_event()): the count for the time left to
 * @expires_ns, at least one; 0 is one tick. A CPU that ticks from the PIT
 * keeps it: its local timer is not running.
 */
void clockevent_program(uint64_t expires_ns)
{
	uint64_t count = apic_timer_period;
	unsigned int cpu = cpu_id();

	if (cpu >= NR_CPUS || !apic_timer_oneshot[cpu])
		return;
	if (expires_ns)
	{
		uint64_t now = ktime_get_ns();
		uint64_t left = expires_ns > now ? expires_ns - now : 0;

		count = left * apic_timer_period / TICK_NSEC;
		if (count == 0)
			count = 1;
		if (count > 0xFFFFFFFFU)
			count = 0xFFFFFFFFU;
	}
	apic_write(APIC_TMICT, (uint32_t)count);
}

int apic_setup_local_timer(void)
{
	unsigned int cpu = cpu_id();

	if (apic_map() != 0 || apic_timer_period == 0 || cpu >= NR_CPUS)
		return -ENODEV;
	apic_enable();
	apic_write(APIC_TDCR, APIC_TDCR_DIV_16);
	apic_write(APIC_LVTT, LOCAL_TIMER_VECTOR);
	apic_timer_oneshot[cpu] = 1;
	apic_write(APIC_TMICT, apic_timer_period);
	return 0;
}
