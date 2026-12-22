// SPDX-License-Identifier: GPL-3.0-only
/*
 * IR0 Kernel — Core system software
 * Copyright (C) 2025-2026 Iván Rodriguez
 *
 * File: workload.c
 * Description: Integration workload (/sbin/init or a host program): the
 *              pressure of a real desktop or game on the kernel, scaled to
 *              the machine. One profile (wl_<profile>.c) is linked in and
 *              runs for WL_SEC seconds; then init pushes a process past the
 *              free memory (guest only) and checks the memory comes back.
 *
 *              The verdict is the data, the processes (all reaped, init
 *              alive) and the memory (free again at the end).
 *
 *              make -C tests/conformance workload PROFILE=aaa SEED=1 SEC=30
 */

#include "workload.h"

#include <sys/mman.h>
#include <sys/prctl.h>
#include <sys/sysinfo.h>
#include <time.h>

#define FUTEX_WAIT 0
#define FUTEX_WAKE 1
#define HOST_CAP_MB 256UL
#define SPIKE_STEP (4UL * MB)
#define SPIKE_ENOMEM 3
#define WL_DONE "IR0_WORKLOAD_DONE"

unsigned long next_rand(unsigned long *s)
{
	unsigned long x = *s;

	x ^= x << 13;
	x ^= x >> 7;
	x ^= x << 17;
	*s = x;
	return x;
}

long now_ns(void)
{
	struct timespec ts;

	S2(SYS_clock_gettime, CLOCK_MONOTONIC, &ts);
	return ts.tv_sec * 1000000000L + ts.tv_nsec;
}

void futex_wait(volatile int *w, int val, long ns)
{
	struct timespec ts = { ns / 1000000000L, ns % 1000000000L };

	S4(SYS_futex, w, FUTEX_WAIT, val, &ts);
}

void futex_wake(volatile int *w)
{
	S3(SYS_futex, w, FUTEX_WAKE, 0x7fffffff);
}

int is_err(long r)
{
	return r < 0 && r > -4096;
}

void put_mb(const char *label, unsigned long bytes)
{
	rt_puts(label);
	rt_putn((long)(bytes / MB));
}

void put_n(const char *label, long v)
{
	rt_puts(label);
	rt_putn(v);
}

static unsigned long free_bytes(void)
{
	struct sysinfo si;

	if (S1(SYS_sysinfo, &si) != 0)
		return 0;
	return (unsigned long)si.freeram * si.mem_unit;
}

static unsigned long total_bytes(void)
{
	struct sysinfo si;

	if (S1(SYS_sysinfo, &si) != 0)
		return 0;
	return (unsigned long)si.totalram * si.mem_unit;
}

static int cpu_count(void)
{
	unsigned long mask[16] = { 0 };
	int n = 0;
	int i;

	if (S3(SYS_sched_getaffinity, 0, sizeof(mask), mask) < 0)
		return 1;
	for (i = 0; i < 16; i++)
		n += __builtin_popcountl(mask[i]);
	return n ? n : 1;
}

/*
 * A process that touches memory past what is free: it ends by ENOMEM from
 * mmap(2) or killed by the kernel, never with init gone.
 */
static const char *spike(unsigned long limit, unsigned long *reached)
{
	volatile unsigned long *got = (volatile unsigned long *)
		S6(SYS_mmap, 0, PG, PROT_READ | PROT_WRITE,
		   MAP_SHARED | MAP_ANONYMOUS, -1, 0);
	int status = 0;
	long pid;

	if (is_err((long)got))
		return "setup";
	*got = 0;
	pid = rt_fork();
	if (pid == 0)
	{
		unsigned long have = 0;

		/* The serial judge expects this name in the kernel's OOM line. */
		S2(SYS_prctl, PR_SET_NAME, "wl-oom");
		while (have < limit)
		{
			long r = S6(SYS_mmap, 0, SPIKE_STEP, PROT_READ | PROT_WRITE,
				    MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
			unsigned long i;

			if (is_err(r))
				rt_exit(SPIKE_ENOMEM);
			for (i = 0; i < SPIKE_STEP; i += PG)
				((volatile char *)r)[i] = 1;
			have += SPIKE_STEP;
			*got = have;
		}
		rt_exit(0);
	}
	if (pid < 0 || rt_wait(pid, &status, 0) != pid)
		return "wait";
	*reached = *got;
	S2(SYS_munmap, got, PG);
	if (RT_SIGNALED(status) && RT_TERMSIG(status) == SIGKILL)
		return "oom_killed";
	if (RT_EXITED(status) && RT_EXITCODE(status) == SPIKE_ENOMEM)
		return "enomem";
	if (RT_EXITED(status) && RT_EXITCODE(status) == 0)
		return "fit";
	return "bad_exit";
}

static void finish(const char *reason)
{
	rt_puts(WL_DONE " result=");
	rt_puts(reason ? "FAIL reason=" : "PASS");
	if (reason)
		rt_puts(reason);
	rt_puts("\n");
}

int rt_main(int argc, char **argv)
{
	static char base[160];
	struct wl_env env;
	unsigned long free0 = free_bytes();
	unsigned long free1;
	unsigned long reached = 0;
	const char *spiked = "skipped";
	const char *reason;
	int status = 0;

	/* What a profile execs: a program that ends at once. */
	if (argc > 1 && rt_streq(argv[1], WL_EXIT_ARG))
		return 0;
	env.exe = argc > 0 ? argv[0] : "";
	env.self = S0(SYS_getpid);
	env.guest = env.self == 1;
	env.cpus = cpu_count();
	env.total = total_bytes();
	env.budget = env.guest || free0 < HOST_CAP_MB * MB ? free0 :
							     HOST_CAP_MB * MB;
	base[0] = '\0';
	rt_cat(base, sizeof(base),
	       argc > 1 && argv[1][0] == '/' ? argv[1] : "/tmp");
	env.base = base;

	rt_puts("# IR0_WORKLOAD profile=");
	rt_puts(wl_profile);
	rt_puts(" machine=" RT_MACHINE);
	put_n(" seed=", (long)WL_SEED);
	put_n(" sec=", WL_SEC);
	put_n(" cpus=", env.cpus);
	put_mb(" mem_total_mb=", env.total);
	put_mb(" free_mb=", free0);
	put_mb(" budget_mb=", env.budget);
	rt_puts("\n");

	reason = wl_run(&env);
	if (env.guest)
	{
		spiked = spike(env.total / 100 * 110, &reached);
		if (!reason && (rt_streq(spiked, "bad_exit") ||
				rt_streq(spiked, "wait") || rt_streq(spiked, "setup")))
			reason = "spike";
	}
	rt_sleep_ms(500);
	free1 = free_bytes();
	rt_puts("# spike=");
	rt_puts(spiked);
	put_mb(" spike_mb=", reached);
	put_mb(" free_before_mb=", free0);
	put_mb(" free_after_mb=", free1);
	rt_puts("\n");
	/* Only init and its page cache stay: the rest comes back. */
	if (env.guest && !reason && free1 + env.total / 100 * 4 < free0)
		reason = "memory_not_back";
	if (S4(SYS_wait4, -1, &status, WNOHANG, 0) != -ECHILD && !reason)
		reason = "children_left";
	finish(reason);
	if (!env.guest)
		return reason ? 1 : 0;
	for (;;)
		rt_sleep_ms(1000);
}
