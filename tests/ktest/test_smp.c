/* SPDX-License-Identifier: GPL-3.0-only */
/*
 * Cross-CPU calls (smp/call_function.c): the function runs on the CPU asked
 * for, once per call, and has run when a waiting call returns. With one CPU
 * online only the local half is exercised.
 */

#include <tests/ktest/ktest_harness.h>
#include <ir0/atomic.h>
#include <ir0/clock.h>
#include <ir0/cpu.h>
#include <ir0/errno.h>
#include <ir0/percpu.h>
#include <ir0/smp.h>
#include <ir0/utsname.h>
#include <string.h>
#include <config.h>

#define SMP_CALL_ROUNDS		1000
#define SMP_RESCHED_WAIT_MS	1000U

static atomic_t calls_on[NR_CPUS];

static void count_this_cpu(void *info)
{
	atomic_add((int)(uintptr_t)info, &calls_on[cpu_id()]);
}

static int resched_ipi_arrives(unsigned int cpu)
{
	volatile uint64_t *seen = &cpu_local_by_id(cpu)->resched_ipis;
	uint64_t deadline = clock_get_uptime_milliseconds() + SMP_RESCHED_WAIT_MS;
	uint64_t before = *seen;

	smp_send_reschedule(cpu);
	while (*seen == before)
	{
		if (clock_get_uptime_milliseconds() > deadline)
			return 0;
	}
	return 1;
}

void ktest_smp_call_function(void)
{
	unsigned int self = cpu_id();
	unsigned int cpu;
	int round;

	KTEST_BEGIN("smp_call_function");
	for (cpu = 0; cpu < NR_CPUS; cpu++)
		atomic_set(&calls_on[cpu], 0);

	for (cpu = 0; cpu < NR_CPUS; cpu++)
	{
		int want = cpu_is_online(cpu) ? 1 : 0;

		KASSERT_EQ(smp_call_function_single(cpu, count_this_cpu,
						    (void *)(uintptr_t)1, 1),
			   want ? 0 : -ENXIO);
		KASSERT_EQ(atomic_read(&calls_on[cpu]), want);
	}

	/* Every other CPU once per round, never this one. */
	for (round = 0; round < SMP_CALL_ROUNDS; round++)
		smp_call_function_many(cpu_online_mask(), count_this_cpu,
				       (void *)(uintptr_t)1, 1);
	for (cpu = 0; cpu < NR_CPUS; cpu++)
	{
		int want = !cpu_is_online(cpu) ? 0 :
			   cpu == self ? 1 : 1 + SMP_CALL_ROUNDS;

		KASSERT_EQ(atomic_read(&calls_on[cpu]), want);
	}

	/* A call that does not wait is not lost when the next one follows. */
	for (round = 0; round < SMP_CALL_ROUNDS; round++)
		smp_call_function_many(cpu_online_mask(), count_this_cpu,
				       (void *)(uintptr_t)1,
				       round == SMP_CALL_ROUNDS - 1);
	for (cpu = 0; cpu < NR_CPUS; cpu++)
	{
		if (!cpu_is_online(cpu) || cpu == self)
			continue;
		KASSERT_EQ(atomic_read(&calls_on[cpu]), 1 + 2 * SMP_CALL_ROUNDS);
		KASSERT(resched_ipi_arrives(cpu));
	}
	KTEST_END();
}

/*
 * uname -v says how the kernel was built, as Linux's UTS_VERSION: "SMP" in
 * a CONFIG_SMP kernel whatever number of CPUs this boot brought up.
 */
void ktest_uname_build_mode(void)
{
	char version[128];

	KTEST_BEGIN("uname_build_mode");
	ir0_utsname_fill_version(version, sizeof(version));
	KASSERT(strstr(version, CONFIG_SMP ? " SMP " : " UP ") != NULL);
	KASSERT(strstr(version, CONFIG_SMP ? " UP " : " SMP ") == NULL);
	KTEST_END();
}
