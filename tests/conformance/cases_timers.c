/**
 * IR0 Kernel — Core system software
 * Copyright (C) 2026  Iván Rodriguez
 *
 * This file is part of the IR0 Operating System.
 * Distributed under the terms of the GNU General Public License v3.0.
 * See the LICENSE file in the project root for full license information.
 *
 * File: cases_timers.c
 * Description: Timers: sleeps shorter than a tick, POSIX timers
 *              (timer_create(2)) and the process-wide CPU itimers.
 */

/* SPDX-License-Identifier: GPL-3.0-only */

#include "conf.h"

#include <sys/time.h>
#include <time.h>

#define WAIT_MS 5000L
#define X86_FLAGS_DF 0x400UL
#define THREAD_FLAGS 0x00010f00UL
#define REARM_PROCS 4
#define REARM_ROUNDS 20000
#define ARCH_SET_GS_ 0x1001
#define ARCH_GET_GS_ 0x1004

/*
 * The rearm children's whole run: 20000 setitimer(2) calls under a 50 us
 * timer take ~4.5 s on an emulated (TCG) arm64. The case proves a race,
 * not speed, so the bound only catches a child that never ends.
 */
#define REARM_WAIT_MS 30000L

/* Linux struct sigevent: 64 bytes, the notification first. */
struct ksigevent
{
	long value;
	int signo;
	int notify;
	int tid;
	char pad[64 - 20];
};

#define KSIGEV_SIGNAL 0

struct kitimerspec
{
	struct timespec interval;
	struct timespec value;
};

static volatile long g_timer_sigs;
static volatile int g_prof_seen;
static volatile int g_spin_stop;

static void on_timer_sig(int sig)
{
	(void)sig;
	g_timer_sigs++;
}

static void on_prof(int sig)
{
	(void)sig;
	g_prof_seen = 1;
}

static long set_blocked(int how, int sig)
{
	unsigned long set = 1UL << (sig - 1);

	return S4(SYS_rt_sigprocmask, how, &set, 0, sizeof(set));
}

/*
 * Linux hrtimers: a sleep shorter than the tick ends close to the time
 * asked, not at the next tick. Fifty sleeps of 100 us take a few ms, far
 * from the 50 ms or more of sleeps that each wait for a 1 ms tick.
 */
int time_short_sleep_precision(void)
{
	struct timespec req = { 0, 100000L };
	long t0;
	long t1;
	int i;

	OK(t0, rt_now_ms());
	for (i = 0; i < 50; i++)
		EXPECT(S4(SYS_clock_nanosleep, CLOCK_MONOTONIC, 0, &req, 0), 0);
	OK(t1, rt_now_ms());
	rt_diag("fifty_100us_sleeps_ms", t1 - t0);
	CHECK(t1 - t0 >= 5);
	CHECK(t1 - t0 < 40);
	return CONF_PASS;
}

/* Mean microseconds of @n sleeps of @req, on this CPU. */
static long sleep_mean_us(const struct timespec *req, int n)
{
	struct timespec a, b;
	int i;

	if (S2(SYS_clock_gettime, CLOCK_MONOTONIC, &a) != 0)
		return -1;
	for (i = 0; i < n; i++)
	{
		if (S4(SYS_clock_nanosleep, CLOCK_MONOTONIC, 0, req, 0) != 0)
			return -1;
	}
	if (S2(SYS_clock_gettime, CLOCK_MONOTONIC, &b) != 0)
		return -1;
	return ((b.tv_sec - a.tv_sec) * 1000000000L + (b.tv_nsec - a.tv_nsec)) /
	       1000L / n;
}

#define SHORT_SLEEPS 101

/*
 * The median: a virtual CPU that its host gives to others is late in some
 * sleeps, a kernel that waits for the tick in most.
 */
static long sleep_median_us(const struct timespec *req)
{
	long us[SHORT_SLEEPS];
	int i;
	int j;

	for (i = 0; i < SHORT_SLEEPS; i++)
	{
		long one = sleep_mean_us(req, 1);

		if (one < 0)
			return one;
		for (j = i; j > 0 && us[j - 1] > one; j--)
			us[j] = us[j - 1];
		us[j] = one;
	}
	return us[SHORT_SLEEPS / 2];
}

/*
 * The same on every CPU: a timer queued on a CPU that does not run the
 * timer queue still ends its sleep close to the time asked (Linux arms
 * the hrtimer on the sleeping CPU; a kernel with one queue must tell the
 * CPU that runs it). What a sleep of 100 us costs beyond one of 1 ns, the
 * fixed cost of the call on this machine (large under emulation), is
 * then well under the 1 ms tick: a sleep that waits for the tick costs
 * close to all of it.
 */
int time_short_sleep_every_cpu(void)
{
	struct timespec req = { 0, 100000L };
	struct timespec tiny = { 0, 1L };
	unsigned long all[16] = { 0 };
	unsigned long one[16];
	long worst = 0;
	int cpu;

	EXPECT(S3(SYS_sched_getaffinity, 0, sizeof(all), all) > 0, 1);
	for (cpu = 0; cpu < 64; cpu++)
	{
		long base;
		long slept;

		if (!(all[0] & (1UL << cpu)))
			continue;
		rt_fill(one, 0, sizeof(one));
		one[0] = 1UL << cpu;
		EXPECT(S3(SYS_sched_setaffinity, 0, sizeof(one), one), 0);
		OK(base, sleep_median_us(&tiny));
		OK(slept, sleep_median_us(&req));
		if (slept - base > worst)
			worst = slept - base;
	}
	EXPECT(S3(SYS_sched_setaffinity, 0, sizeof(all), all), 0);
	rt_diag("worst_100us_sleep_beyond_1ns_us", worst);
	CHECK(worst >= 50);
	CHECK(worst < 700);
	return CONF_PASS;
}

/* Wait up to @ms for @n timer signals; how many came. */
static long wait_timer_sigs(long n, long ms)
{
	long end = rt_now_ms() + ms;

	while (g_timer_sigs < n && rt_now_ms() < end)
		rt_sleep_ms(2);
	return g_timer_sigs;
}

/*
 * timer_create(2) with SIGEV_SIGNAL: a one-shot timer signals once and
 * reads 0 after; a periodic one whose signal is blocked counts the
 * expiries it could not signal (timer_getoverrun(2)); a deleted timer is
 * gone.
 */
int time_posix_timer(void)
{
	struct ksigevent ev;
	struct kitimerspec its;
	struct kitimerspec cur;
	int id = -1;
	long overrun;

	rt_fill(&ev, 0, sizeof(ev));
	ev.signo = SIGUSR1;
	ev.notify = KSIGEV_SIGNAL;
	ev.value = 77;
	g_timer_sigs = 0;
	CHECK(rt_sigaction(SIGUSR1, on_timer_sig, 0, 0) == 0);
	EXPECT_ERR(S3(SYS_timer_create, 77, &ev, &id), EINVAL);
	EXPECT(S3(SYS_timer_create, CLOCK_MONOTONIC, &ev, &id), 0);
	CHECK(id >= 0);

	rt_fill(&its, 0, sizeof(its));
	its.value.tv_nsec = 30000000L;
	EXPECT(S4(SYS_timer_settime, id, 0, &its, 0), 0);
	EXPECT(S2(SYS_timer_gettime, id, &cur), 0);
	CHECK(cur.value.tv_sec == 0 && cur.value.tv_nsec > 0 &&
	      cur.value.tv_nsec <= 30000000L);
	EXPECT(wait_timer_sigs(1, 1000), 1);
	EXPECT(S2(SYS_timer_gettime, id, &cur), 0);
	CHECK(cur.value.tv_sec == 0 && cur.value.tv_nsec == 0);

	/* Every 2 ms for 60 ms, the signal blocked: one signal, overruns. */
	CHECK(set_blocked(SIG_BLOCK, SIGUSR1) == 0);
	its.interval.tv_nsec = 2000000L;
	its.value.tv_nsec = 2000000L;
	EXPECT(S4(SYS_timer_settime, id, 0, &its, 0), 0);
	rt_sleep_ms(60);
	/* Delivered at the unblock; re-arming first would drop it (Linux). */
	CHECK(set_blocked(SIG_UNBLOCK, SIGUSR1) == 0);
	OK(overrun, S1(SYS_timer_getoverrun, id));
	rt_fill(&its, 0, sizeof(its));
	EXPECT(S4(SYS_timer_settime, id, 0, &its, 0), 0);
	CHECK(g_timer_sigs >= 2);
	rt_diag("overrun", overrun);
	CHECK(overrun >= 5);

	EXPECT(S1(SYS_timer_delete, id), 0);
	EXPECT_ERR(S2(SYS_timer_gettime, id, &cur), EINVAL);
	EXPECT_ERR(S1(SYS_timer_delete, id), EINVAL);
	return CONF_PASS;
}

static int spin_until_stopped(void *arg)
{
	(void)arg;
	while (!g_spin_stop)
		;
	return 0;
}

/*
 * ITIMER_PROF counts the CPU time of the whole process (Linux keeps the
 * CPU itimers in signal_struct): a thread that spins while the one that
 * armed the timer sleeps still makes it fire.
 */
int time_itimer_prof_process(void)
{
	static char stack[16384] __attribute__((aligned(16)));
	struct itimerval it = { { 0, 0 }, { 0, 20000 } };
	int status = 0;
	long pid;
	long end;

	OK(pid, rt_fork());
	if (pid == 0)
	{
		if (rt_sigaction(SIGPROF, on_prof, 0, 0) != 0 ||
		    S3(SYS_setitimer, ITIMER_PROF, &it, 0) != 0)
			rt_exit(2);
		if (rt_clone_fn(THREAD_FLAGS, stack + sizeof(stack),
				spin_until_stopped, 0) < 0)
			rt_exit(3);
		end = rt_now_ms() + 2000;
		while (!g_prof_seen && rt_now_ms() < end)
			rt_sleep_ms(10);
		g_spin_stop = 1;
		S1(SYS_exit_group, g_prof_seen ? 0 : 1);
	}
	EXPECT(conf_child_status(pid, &status, WAIT_MS), pid);
	EXPECT(status, 0);
	return CONF_PASS;
}

/*
 * setitimer(2) re-arms ITIMER_REAL while the timer fires on another CPU,
 * over and over, and the process then ends: the kernel's timer stays in
 * one piece and nothing fires for a process that is gone. Several
 * processes at once, so their timers share the queue.
 */
int time_itimer_real_rearm_exit(void)
{
	struct itimerval fast = { { 0, 50 }, { 0, 50 } };
	struct itimerval off = { { 0, 0 }, { 0, 0 } };
	long pids[REARM_PROCS];
	int status = 0;
	int i;
	int n;

	for (i = 0; i < REARM_PROCS; i++)
	{
		OK(pids[i], rt_fork());
		if (pids[i] == 0)
		{
			if (rt_sigaction(SIGALRM, SIG_IGN, 0, 0) != 0)
				rt_exit(2);
			for (n = 0; n < REARM_ROUNDS; n++)
			{
				if (S3(SYS_setitimer, ITIMER_REAL,
				       (n % 16) ? &fast : &off, 0) != 0)
					rt_exit(3);
			}
			/* Ends with the timer armed: exit stops it. */
			rt_exit(0);
		}
	}
	for (i = 0; i < REARM_PROCS; i++)
	{
		EXPECT(conf_child_status(pids[i], &status, REARM_WAIT_MS), pids[i]);
		EXPECT(status, 0);
	}
	/* Time for a stale timer to fire into a freed process. */
	rt_sleep_ms(100);
	OK(pids[0], rt_fork());
	if (pids[0] == 0)
		rt_exit(0);
	EXPECT(conf_child_status(pids[0], &status, WAIT_MS), pids[0]);
	EXPECT(status, 0);
	return CONF_PASS;
}

/*
 * A periodic ITIMER_REAL runs again only once its SIGALRM is taken (Linux
 * it_real_fn() and dequeue_signal()): while the signal is blocked and
 * pending the timer is stopped, and getitimer(2) says 0 left; taking the
 * signal arms it one interval on. An ignored SIGALRM is never taken, so the
 * timer fires once and costs nothing more.
 */
int time_itimer_real_runs_on_dequeue(void)
{
	struct itimerval every = { { 0, 10000 }, { 0, 10000 } };
	struct itimerval off = { { 0, 0 }, { 0, 0 } };
	struct itimerval left;
	struct timespec ts = { 1, 0 };
	unsigned long mask = SIGBIT(SIGALRM);
	siginfo_t info;
	int status = 0;
	long pid;

	OK(pid, rt_fork());
	if (pid == 0)
	{
		if (S4(SYS_rt_sigprocmask, SIG_BLOCK, &mask, 0, 8) != 0 ||
		    S3(SYS_setitimer, ITIMER_REAL, &every, 0) != 0)
			rt_exit(2);
		rt_sleep_ms(60);
		if (S2(SYS_getitimer, ITIMER_REAL, &left) != 0 ||
		    left.it_value.tv_sec != 0 || left.it_value.tv_usec != 0 ||
		    left.it_interval.tv_usec != 10000)
			rt_exit(3);
		if (S4(SYS_rt_sigtimedwait, &mask, &info, &ts, 8) != SIGALRM)
			rt_exit(4);
		if (S2(SYS_getitimer, ITIMER_REAL, &left) != 0 ||
		    left.it_value.tv_usec == 0)
			rt_exit(5);
		(void)S3(SYS_setitimer, ITIMER_REAL, &off, 0);
		rt_exit(0);
	}
	EXPECT(conf_child_status(pid, &status, WAIT_MS), pid);
	EXPECT(status, 0);
	return CONF_PASS;
}

#if defined(__x86_64__)
static volatile int df_ticks;
static volatile int df_in_handler;

static void df_handler(int sig)
{
	unsigned long flags;

	(void)sig;
	__asm__ volatile("pushf; pop %0" : "=r"(flags));
	if (flags & X86_FLAGS_DF)
		df_in_handler = 1;
	df_ticks++;
}

/* Spin with the direction flag set, as a backward memmove() leaves it. */
static void spin_with_df(unsigned long n)
{
	__asm__ volatile("std\n1: dec %0\n jnz 1b\n cld"
			 : "+r"(n) : : "cc", "memory");
}

static long uname_with_df(void *buf)
{
	long ret;

	__asm__ volatile("std\n syscall\n cld"
			 : "=a"(ret)
			 : "a"((long)SYS_uname), "D"(buf)
			 : "rcx", "r11", "cc", "memory");
	return ret;
}
#endif

/*
 * The x86 direction flag is the user's: a syscall or an interrupt that finds
 * it set must not run the kernel with it (Linux masks DF in SYSCALL and clears
 * it on every entry), and a handler starts with it clear (Linux
 * setup_rt_frame()). Otherwise the kernel copies memory backwards.
 */
int x86_entry_clears_direction_flag(void)
{
#if defined(__x86_64__)
	struct itimerval every = { { 0, 1000 }, { 0, 1000 } };
	struct itimerval off = { { 0, 0 }, { 0, 0 } };
	char want[6 * 65];
	char got[6 * 65];
	int status = 0;
	long pid;

	OK(pid, rt_fork());
	if (pid == 0)
	{
		unsigned i;

		if (S1(SYS_uname, want) != 0)
			rt_exit(2);
		for (i = 0; i < sizeof(got); i++)
			got[i] = 0;
		if (uname_with_df(got) != 0)
			rt_exit(3);
		for (i = 0; i < sizeof(got); i++)
			if (got[i] != want[i])
				rt_exit(4);
		if (rt_sigaction(SIGALRM, df_handler, 0, 0) != 0 ||
		    S3(SYS_setitimer, ITIMER_REAL, &every, 0) != 0)
			rt_exit(5);
		for (i = 0; i < 50 && df_ticks < 20; i++)
			spin_with_df(20000000UL);
		(void)S3(SYS_setitimer, ITIMER_REAL, &off, 0);
		if (df_ticks == 0)
			rt_exit(6);
		if (df_in_handler)
			rt_exit(7);
		rt_exit(0);
	}
	EXPECT(conf_child_status(pid, &status, WAIT_MS), pid);
	EXPECT(status, 0);
	return CONF_PASS;
#else
	return CONF_TCONF;
#endif
}

#if defined(__x86_64__)
static unsigned long gs_word(void)
{
	unsigned long v;

	__asm__ volatile("mov %%gs:0, %0" : "=r"(v));
	return v;
}
#endif

/*
 * arch_prctl(2) ARCH_SET_GS: the user's own GS base, kept across switches
 * and inherited by fork (Linux thread.gsbase). Firefox's wasm sandbox
 * (wasm2c "segue") puts the linear memory there and aborted on EINVAL.
 */
int x86_arch_prctl_gs_base(void)
{
#if defined(__x86_64__)
	static unsigned long mine[2] = { 0x5e9be5e9be5e9beUL, 0 };
	static unsigned long theirs[2] = { 0x7e57ab1e7e57ab1eUL, 0 };
	unsigned long got = 0;
	int status = 0;
	long pid;
	int i;

	EXPECT(S2(SYS_arch_prctl, ARCH_SET_GS_, (long)mine), 0);
	EXPECT(S2(SYS_arch_prctl, ARCH_GET_GS_, (long)&got), 0);
	EXPECT(got, (unsigned long)mine);
	EXPECT(gs_word(), mine[0]);
	pid = rt_fork();
	CHECK(pid >= 0);
	if (pid == 0)
	{
		if (gs_word() != mine[0])
			rt_exit(2);
		if (S2(SYS_arch_prctl, ARCH_SET_GS_, (long)theirs) != 0)
			rt_exit(3);
		for (i = 0; i < 200; i++)
		{
			S0(SYS_sched_yield);
			if (gs_word() != theirs[0])
				rt_exit(4);
		}
		rt_exit(0);
	}
	/* Both run on the same CPUs: each switch must bring its own base. */
	for (i = 0; i < 200; i++)
	{
		S0(SYS_sched_yield);
		EXPECT(gs_word(), mine[0]);
	}
	EXPECT(conf_child_status(pid, &status, WAIT_MS), pid);
	EXPECT(status, 0);
	EXPECT_ERR(S2(SYS_arch_prctl, ARCH_SET_GS_, -4096L), EPERM);
	EXPECT(S2(SYS_arch_prctl, ARCH_SET_GS_, 0), 0);
	return CONF_PASS;
#else
	return CONF_TCONF;
#endif
}
