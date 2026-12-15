/* SPDX-License-Identifier: GPL-3.0-only */
/*
 * Secondary CPU bring-up, the generic half (smp-scheduler-design.md D7,
 * stage S2; Linux kernel/cpu.c bringup_cpu() and kernel/smpboot.c). The
 * ISA half enumerates the CPUs and starts each one (<ir0/smp.h>).
 *
 * An AP runs no tasks until S5 gives each CPU its runqueue: it installs
 * its idle task as current, starts its local timer, marks itself online
 * and waits for interrupts. It never calls schedule() and never takes the
 * rq lock; it takes the big lock (S3) only as an idle loop does.
 */

#include <ir0/atomic.h>
#include <ir0/clock.h>
#include <ir0/cpu.h>
#include <ir0/cpu_info.h>
#include <ir0/errno.h>
#include <ir0/ktm/klog.h>
#include <ir0/percpu.h>
#include <ir0/process.h>
#include <ir0/smp.h>
#include <ir0/smp_lock.h>
#include <ir0/tlb.h>
#include <ir0/tlb_sync.h>
#include <config.h>

/* Linux waits up to 10 s for an AP; QEMU and firmware answer in ms. */
#define SMP_AP_ONLINE_TIMEOUT_MS	2000U
/* Time the boot CPU lets the APs' local timers run before it checks them. */
#define SMP_AP_TIMER_CHECK_MS		50U

/*
 * Linux smp_store_cpu_info(): the running CPU records its identification
 * registers for /proc/cpuinfo and logs the hardware id it read.
 */
static void smp_store_cpu_info(void)
{
	uint64_t hwid = cpuinfo_store_cpu();

	klog_info_fmt("SMP", "CPU%u: hardware id 0x%llx", cpu_id(),
		      (unsigned long long)hwid);
}

void secondary_start_kernel(void)
{
	struct ir0_cpu_local *cpu = cpu_local();

	process_set_current(cpu->idle);
	mm_tlb_note_root(mm_current_root());
	smp_store_cpu_info();
	cpu_local_timer_init();
	set_cpu_online(cpu->logical_id);
	for (;;)
	{
		disable_interrupts();
		/*
		 * Nothing runs here until S4, so the AP never takes the big lock:
		 * taking and dropping it on every tick only fought the CPU in the
		 * kernel for it, and three APs spinning on it starved a CPU doing
		 * PIO disk I/O until its waits timed out (smp-config-x86 hang).
		 */
		cpu_idle();
	}
}

static int smp_wait_ms(unsigned int cpu, uint64_t ms)
{
	uint64_t deadline = clock_get_uptime_milliseconds() + ms;

	while (!cpu_is_online(cpu))
	{
		if (clock_get_uptime_milliseconds() > deadline)
			return -ETIMEDOUT;
	}
	return 0;
}

/* Linux cpu_up() -> bringup_cpu(): idle task, ISA start, wait online. */
static int cpu_up(unsigned int cpu)
{
	process_t *idle = fork_idle(cpu);
	int ret;

	if (!idle)
		return -ENOMEM;
	ret = __cpu_up(cpu, idle);
	if (ret != 0)
		return ret;
	return smp_wait_ms(cpu, SMP_AP_ONLINE_TIMEOUT_MS);
}

/* Every online AP must have taken local timer interrupts by now. */
static void smp_check_local_timers(void)
{
	uint64_t until = clock_get_uptime_milliseconds() + SMP_AP_TIMER_CHECK_MS;
	unsigned int cpu;
	int ok = 1;

	while (clock_get_uptime_milliseconds() <= until)
		;
	for (cpu = 1; cpu < NR_CPUS; cpu++)
	{
		struct ir0_cpu_local *area;

		if (!cpu_is_online(cpu))
			continue;
		area = cpu_local_by_id(cpu);
		klog_info_fmt("SMP", "CPU%u local timer: %llu ticks", cpu,
			      (unsigned long long)area->local_timer_ticks);
		if (area->local_timer_ticks == 0)
			ok = 0;
	}
	klog_smoke(ok ? "SMP_AP_TIMER_OK" : "SMP_AP_TIMER_FAIL");
}

static void smp_note_call(void *info)
{
	atomic_add(1, &((atomic_t *)info)[cpu_id()]);
}

/*
 * Every online AP must answer a cross-CPU call, once, and have taken the
 * reschedule interrupt smp_init() sent before the timer check.
 */
static void smp_check_ipis(void)
{
	static atomic_t answered[NR_CPUS];
	unsigned int cpu;
	int ok = 1;

	smp_call_function_many(cpu_online_mask(), smp_note_call, answered, 1);
	for (cpu = 1; cpu < NR_CPUS; cpu++)
	{
		if (!cpu_is_online(cpu))
			continue;
		if (atomic_read(&answered[cpu]) != 1 ||
		    cpu_local_by_id(cpu)->resched_ipis == 0)
			ok = 0;
	}
	klog_smoke(ok ? "SMP_IPI_OK" : "SMP_IPI_FAIL");
}

void smp_init(void)
{
	unsigned int cpu;
	int ret;

	smp_store_cpu_info();
	/*
	 * The boot thread holds the big lock from here to its first schedule()
	 * (Linux start_kernel()): the APs it starts run no kernel code before
	 * userspace does.
	 */
	lock_kernel();
	if (!CONFIG_SMP)
		return;
	smp_prepare_cpus();
	for (cpu = 1; cpu < NR_CPUS; cpu++)
	{
		if (!cpu_is_present(cpu) || cpu_is_online(cpu))
			continue;
		ret = cpu_up(cpu);
		if (ret != 0)
			klog_warn_fmt("SMP", "CPU%u failed to come online (%d)",
				      cpu, ret);
	}
	klog_info_fmt("SMP", "Brought up %u CPUs", cpu_online_count());
	if (cpu_online_count() > 1)
	{
		for (cpu = 1; cpu < NR_CPUS; cpu++)
			smp_send_reschedule(cpu);
		smp_check_local_timers();
		smp_check_ipis();
	}
}
