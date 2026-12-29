/* SPDX-License-Identifier: GPL-3.0-only */
/*
 * IR0 Kernel — Core system software
 * Copyright (C) 2026  Iván Rodriguez
 *
 * File: cases_sched.c
 * Description: Linux ABI conformance cases of the scheduling policies: the
 *              sched_* calls, who may use them, and which task runs when a
 *              real-time one is on the same CPU.
 */

#include "conf.h"

#include <signal.h>
#include <stdint.h>
#include <string.h>
#include <netinet/in.h>
#include <sys/mman.h>
#include <sys/resource.h>
#include <sys/socket.h>
#include <time.h>

#define WAIT_MS 20000L
#define PG 4096L
#define USER_UID 1000
/* Linux uapi/linux/sched.h: VM, FS, FILES, SIGHAND, THREAD. */
#define THREAD_FLAGS 0x00010f00UL
/* Linux uapi/linux/sched.h */
#define POL_NORMAL 0
#define POL_FIFO 1
#define POL_RR 2
#define POL_BATCH 3
#define POL_IDLE 5
#define POL_RESET_ON_FORK 0x40000000L
#define ATTR_RESET_ON_FORK 1UL
#define ATTR_SIZE_VER0 48U
#define ATTR_SIZE 56U
/* Of each second Linux leaves others 50 ms: ask for part of it. */
#define HOG_MS 2300L
#define OTHERS_MIN_MS 20L
/* A flood of lo by a normal task, under a real-time one that sends too. */
#define LO_FLOOD	32768
#define LO_ROUNDS	200
#define LO_WAIT_MS	100
#define ALONE_MS 200L
#define RT_PERIOD "/proc/sys/kernel/sched_rt_period_us"
#define RT_RUNTIME "/proc/sys/kernel/sched_rt_runtime_us"
#define RR_SLICE "/proc/sys/kernel/sched_rr_timeslice_ms"

enum then
{
	THEN_SLEEP,
	THEN_LOWER,	/* go on as an SCHED_NORMAL task */
	THEN_EXIT,
	THEN_LEAVE,	/* go on, on the CPUs of leave_mask */
};

static unsigned long leave_mask;

struct attr
{
	uint32_t size;
	uint32_t policy;
	uint64_t flags;
	int32_t nice;
	uint32_t priority;
	uint64_t runtime;
	uint64_t deadline;
	uint64_t period;
	uint32_t util_min;
	uint32_t util_max;
	uint64_t beyond;
};

static long set_policy(long pid, long policy, int priority)
{
	return S3(SYS_sched_setscheduler, pid, policy, &priority);
}

static long get_priority(long pid)
{
	int priority = -1;
	long rc = S2(SYS_sched_getparam, pid, &priority);

	return rc < 0 ? rc : priority;
}

/* Field @n of /proc/self/stat, counted from 1 as proc(5) does. */
static long stat_field(int n)
{
	char buf[1024];
	const char *p;
	long fd = S3(SYS_openat, AT_FDCWD, "/proc/self/stat", 0);
	long len;
	int i;

	if (fd < 0)
		return -1000;
	len = S3(SYS_read, fd, buf, sizeof(buf) - 1);
	S1(SYS_close, fd);
	if (len <= 0)
		return -1000;
	buf[len] = '\0';
	p = strrchr(buf, ')');
	for (i = 2; p && i < n; i++)
		p = strchr(p + 1, ' ');
	if (!p)
		return -1000;
	return p[1] == '-' ? -rt_atol(p + 2) : rt_atol(p + 1);
}

/* sched_setscheduler(2) and its relatives, and what each refuses. */
int sched_policy_calls(void)
{
	struct timespec ts;
	int status = 0;
	long pid;

	EXPECT(S1(SYS_sched_get_priority_max, POL_FIFO), 99);
	EXPECT(S1(SYS_sched_get_priority_min, POL_RR), 1);
	EXPECT(S1(SYS_sched_get_priority_max, POL_IDLE), 0);
	EXPECT_ERR(S1(SYS_sched_get_priority_max, 77), EINVAL);
	EXPECT(S1(SYS_sched_getscheduler, 0), POL_NORMAL);
	EXPECT(get_priority(0), 0);
	EXPECT_ERR(set_policy(0, POL_FIFO, 0), EINVAL);
	EXPECT_ERR(set_policy(0, POL_FIFO, 100), EINVAL);
	EXPECT_ERR(set_policy(0, POL_NORMAL, 1), EINVAL);
	EXPECT_ERR(set_policy(0, 77, 0), EINVAL);
	EXPECT_ERR(set_policy(-1, POL_FIFO, 1), EINVAL);
	EXPECT_ERR(set_policy(999999, POL_FIFO, 1), ESRCH);
	EXPECT_ERR(S3(SYS_sched_setscheduler, 0, POL_FIFO, 0), EINVAL);
	EXPECT_ERR(S3(SYS_sched_setscheduler, 0, POL_FIFO, 8), EFAULT);

	EXPECT(set_policy(0, POL_RR | POL_RESET_ON_FORK, 10), 0);
	EXPECT(S1(SYS_sched_getscheduler, 0), POL_RR | POL_RESET_ON_FORK);
	EXPECT(get_priority(0), 10);
	EXPECT(stat_field(18), -11);
	EXPECT(stat_field(40), 10);
	EXPECT(stat_field(41), POL_RR);
	EXPECT(S2(SYS_sched_rr_get_interval, 0, &ts), 0);
	EXPECT(ts.tv_sec, 0);
	EXPECT(ts.tv_nsec, 100000000);
	OK(pid, rt_fork());
	if (pid == 0)
		rt_exit(S1(SYS_sched_getscheduler, 0) == POL_NORMAL && get_priority(0) == 0 ? 0 : 1);
	EXPECT(conf_child_status(pid, &status, WAIT_MS), pid);
	EXPECT(status, 0);

	EXPECT(set_policy(0, POL_FIFO, 7), 0);
	EXPECT(S2(SYS_sched_rr_get_interval, 0, &ts), 0);
	EXPECT(ts.tv_nsec, 0);
	OK(pid, rt_fork());
	if (pid == 0)
		rt_exit(S1(SYS_sched_getscheduler, 0) == POL_FIFO && get_priority(0) == 7 ? 0 : 1);
	EXPECT(conf_child_status(pid, &status, WAIT_MS), pid);
	EXPECT(status, 0);
	{
		int priority = 9;

		EXPECT(S2(SYS_sched_setparam, 0, &priority), 0);
	}
	EXPECT(S1(SYS_sched_getscheduler, 0), POL_FIFO);
	EXPECT(get_priority(0), 9);
	EXPECT(set_policy(0, POL_BATCH, 0), 0);
	EXPECT(S1(SYS_sched_getscheduler, 0), POL_BATCH);
	EXPECT(set_policy(0, POL_IDLE, 0), 0);
	EXPECT(set_policy(0, POL_NORMAL, 0), 0);
	EXPECT(stat_field(18), 20);
	return CONF_PASS;
}

/* sched_setattr(2) and sched_getattr(2), and the sizes they take. */
int sched_attr_sizes(void)
{
	struct attr a;

	memset(&a, 0, sizeof(a));
	a.size = ATTR_SIZE_VER0;
	a.policy = POL_FIFO;
	a.priority = 12;
	a.flags = ATTR_RESET_ON_FORK;
	EXPECT(S3(SYS_sched_setattr, 0, &a, 0), 0);
	memset(&a, 0xff, sizeof(a));
	EXPECT(S4(SYS_sched_getattr, 0, &a, sizeof(a), 0), 0);
	EXPECT(a.size, ATTR_SIZE);
	EXPECT(a.policy, POL_FIFO);
	EXPECT(a.priority, 12);
	EXPECT(a.flags, ATTR_RESET_ON_FORK);
	EXPECT(a.beyond, 0);
	EXPECT_ERR(S4(SYS_sched_getattr, 0, &a, ATTR_SIZE_VER0 - 1, 0), EINVAL);
	EXPECT_ERR(S4(SYS_sched_getattr, 0, &a, sizeof(a), 1), EINVAL);

	memset(&a, 0, sizeof(a));
	a.size = sizeof(a);
	a.nice = 5;
	EXPECT(S3(SYS_sched_setattr, 0, &a, 0), 0);
	EXPECT(S2(SYS_getpriority, PRIO_PROCESS, 0), 15);
	a.beyond = 1;
	EXPECT_ERR(S3(SYS_sched_setattr, 0, &a, 0), E2BIG);
	EXPECT(a.size, ATTR_SIZE);
	a.size = ATTR_SIZE_VER0 - 1;
	EXPECT_ERR(S3(SYS_sched_setattr, 0, &a, 0), E2BIG);
	EXPECT_ERR(S3(SYS_sched_setattr, 0, 0, 0), EINVAL);
	return CONF_PASS;
}

static int limit_thread(void *arg)
{
	struct rlimit lim = { 3000, 4000 };

	(void)arg;
	return S2(SYS_setrlimit, RLIMIT_RTTIME, &lim) == 0 ? 0 : 1;
}

/* A thread sets a limit of its process; then what another user may not. */
static int limit_child(const int *go)
{
	static char stack[16384] __attribute__((aligned(16)));
	struct rlimit lim = { 0, 0 };
	char c;
	int i;

	if (S3(SYS_read, go[0], &c, 1) != 1 ||
	    S2(SYS_getrlimit, RLIMIT_RTTIME, &lim) != 0 ||
	    lim.rlim_cur != 5000 || lim.rlim_max != 6000)
		return 1;
	if (rt_clone_fn(THREAD_FLAGS, stack + sizeof(stack), limit_thread, 0) < 0)
		return 2;
	for (i = 0; i < 200 && lim.rlim_cur != 3000; i++)
	{
		rt_sleep_ms(10);
		S2(SYS_getrlimit, RLIMIT_RTTIME, &lim);
	}
	if (lim.rlim_cur != 3000 || lim.rlim_max != 4000)
		return 3;
	if (S1(SYS_setuid, USER_UID) != 0)
		return 4;
	if (S4(SYS_prlimit64, 1, RLIMIT_RTTIME, 0, &lim) != -EPERM)
		return 5;
	lim.rlim_max = 5000;
	return S2(SYS_setrlimit, RLIMIT_RTTIME, &lim) == -EPERM ? 0 : 6;
}

/* prlimit64(2) on another process, and limits that all its threads share. */
int prlimit_other_process(void)
{
	struct rlimit lim = { 5000, 6000 };
	struct rlimit old = { 0, 0 };
	int go[2];
	int status = 0;
	long pid;

	EXPECT(S2(SYS_pipe2, go, 0), 0);
	OK(pid, rt_fork());
	if (pid == 0)
		rt_exit(limit_child(go));
	EXPECT(S4(SYS_prlimit64, pid, RLIMIT_RTTIME, &lim, &old), 0);
	EXPECT(old.rlim_cur == RLIM_INFINITY, 1);
	EXPECT(S4(SYS_prlimit64, pid, RLIMIT_RTTIME, 0, &old), 0);
	EXPECT(old.rlim_cur, 5000);
	EXPECT(old.rlim_max, 6000);
	EXPECT_ERR(S4(SYS_prlimit64, 999999, RLIMIT_RTTIME, 0, &old), ESRCH);
	EXPECT(S3(SYS_write, go[1], "", 1), 1);
	EXPECT(conf_child_status(pid, &status, WAIT_MS), pid);
	EXPECT(status, 0);
	return CONF_PASS;
}

/* 0, or the number of the step that did not go as on Linux. */
static int user_steps(void)
{
	struct rlimit lim = { 5, 5 };

	if (S4(SYS_prlimit64, 0, RLIMIT_RTPRIO, &lim, 0) != 0)
		return 1;
	if (S1(SYS_setuid, USER_UID) != 0)
		return 11;
	if (set_policy(0, POL_FIFO, 6) != -EPERM)
		return 2;
	if (set_policy(0, POL_FIFO, 5) != 0)
		return 3;
	if (set_policy(1, POL_NORMAL, 0) != -EPERM)
		return 4;
	lim.rlim_cur = 0;
	if (S4(SYS_prlimit64, 0, RLIMIT_RTPRIO, &lim, 0) != 0)
		return 5;
	if (set_policy(0, POL_FIFO, 3) != 0 || set_policy(0, POL_FIFO, 4) != -EPERM)
		return 6;
	if (set_policy(0, POL_RR, 1) != -EPERM)
		return 7;
	if (set_policy(0, POL_NORMAL | POL_RESET_ON_FORK, 0) != 0)
		return 8;
	if (set_policy(0, POL_NORMAL, 0) != -EPERM)
		return 9;
	if (set_policy(0, POL_IDLE | POL_RESET_ON_FORK, 0) != 0 ||
	    set_policy(0, POL_NORMAL | POL_RESET_ON_FORK, 0) != -EPERM)
		return 10;
	return 0;
}

/* A user has the priorities of RLIMIT_RTPRIO, and may always go down. */
int sched_user_limits(void)
{
	struct rlimit lim;
	int status = 0;
	long pid;

	EXPECT(S4(SYS_prlimit64, 0, RLIMIT_RTPRIO, 0, &lim), 0);
	EXPECT(lim.rlim_cur, 0);
	EXPECT(S1(SYS_sched_getscheduler, 0), POL_NORMAL);
	OK(pid, rt_fork());
	if (pid == 0)
		rt_exit(user_steps());
	EXPECT(conf_child_status(pid, &status, WAIT_MS), pid);
	EXPECT(status, 0);
	return CONF_PASS;
}

static int pin_here(void)
{
	unsigned int cpu = 0;
	unsigned long mask;

	if (S3(SYS_getcpu, &cpu, 0, 0) != 0)
		return -1;
	mask = 1UL << cpu;
	return (int)S3(SYS_sched_setaffinity, 0, sizeof(mask), &mask);
}

static void spin_ms(long ms)
{
	long end = rt_now_ms() + ms;

	while (rt_now_ms() < end)
		;
}

/* Milliseconds of CPU @clock has counted. */
static long cpu_ms(long clock)
{
	struct timespec ts = { 0 };

	if (S2(SYS_clock_gettime, clock, &ts) != 0)
		return -1;
	return ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

/* The CPU clock of process @pid (Linux MAKE_PROCESS_CPUCLOCK, CPUCLOCK_SCHED). */
static long clock_of(long pid)
{
	return (int)(~(unsigned int)pid << 3 | 2);
}

/* A child of this policy that never sleeps, on the CPU of the caller. */
static long start_spinner(long policy, int priority, volatile long *turns)
{
	long pid = rt_fork();

	if (pid == 0)
	{
		S5(SYS_prctl, 1 /* PR_SET_PDEATHSIG */, SIGKILL, 0, 0, 0);
		if (set_policy(0, policy, priority) != 0)
			rt_exit(1);
		for (;;)
			(*turns)++;
	}
	return pid;
}

static volatile long *shared_counter(void)
{
	long p = S6(SYS_mmap, 0, PG, PROT_READ | PROT_WRITE,
		    MAP_SHARED | MAP_ANONYMOUS | MAP_POPULATE, -1, 0);

	return p < 0 && p > -4096 ? 0 : (volatile long *)p;
}

static int end_child(long pid)
{
	int status = 0;

	S2(SYS_kill, pid, SIGKILL);
	return conf_child_status(pid, &status, WAIT_MS) == pid && status == SIGKILL;
}

/* Others of the CPU do not run while a real-time task does, but do in time. */
int sched_fifo_before_others(void)
{
	volatile long *turns = shared_counter();
	long before;
	long after;
	long used;
	long pid;

	EXPECT(turns != 0, 1);
	EXPECT(pin_here(), 0);
	EXPECT(set_policy(0, POL_FIFO, 10), 0);
	OK(pid, start_spinner(POL_NORMAL, 0, turns));
	rt_sleep_ms(50);
	before = *turns;
	spin_ms(ALONE_MS);
	after = *turns;
	EXPECT(before > 0, 1);
	EXPECT(after - before, 0);

	/* Linux takes the CPU from it for 5% of each second. */
	used = cpu_ms(clock_of(pid));
	spin_ms(HOG_MS);
	used = cpu_ms(clock_of(pid)) - used;
	rt_diag("ms the other task ran", used);
	EXPECT(used >= OTHERS_MIN_MS, 1);
	EXPECT(used < HOG_MS / 4, 1);
	EXPECT(end_child(pid), 1);
	return CONF_PASS;
}

/*
 * A real-time task takes the CPU from one that floods lo, again and again,
 * and what it sends by lo to itself is there while it keeps the CPU: it
 * never waits for the task it interrupted to deliver it.
 */
int sched_fifo_sends_by_lo(void)
{
	static char big[LO_FLOOD];
	struct sockaddr_in to[2] = { { .sin_family = AF_INET }, { .sin_family = AF_INET } };
	unsigned int len = sizeof(to[0]);
	char got;
	long fd[2];
	long pid;
	int i;

	for (i = 0; i < 2; i++)
	{
		to[i].sin_addr.s_addr = htonl(INADDR_LOOPBACK);
		OK(fd[i], S3(SYS_socket, AF_INET, SOCK_DGRAM, 0));
		EXPECT(S3(SYS_bind, fd[i], &to[i], len), 0);
		EXPECT(S3(SYS_getsockname, fd[i], &to[i], &len), 0);
	}
	EXPECT(pin_here(), 0);
	OK(pid, rt_fork());
	if (pid == 0)
	{
		S5(SYS_prctl, 1 /* PR_SET_PDEATHSIG */, SIGKILL, 0, 0, 0);
		for (;;)
			S6(SYS_sendto, fd[1], big, sizeof(big), 0, &to[1], len);
	}
	EXPECT(set_policy(0, POL_FIFO, 10), 0);
	for (i = 0; i < LO_ROUNDS; i++)
	{
		long end;
		long n;

		rt_sleep_ms(1);
		EXPECT(S6(SYS_sendto, fd[0], "x", 1, 0, &to[0], len), 1);
		end = rt_now_ms() + LO_WAIT_MS;
		do
			n = S6(SYS_recvfrom, fd[0], &got, 1, MSG_DONTWAIT, 0, 0);
		while (n == -EAGAIN && rt_now_ms() < end);
		EXPECT(n, 1);
	}
	EXPECT(set_policy(0, POL_NORMAL, 0), 0);
	EXPECT(end_child(pid), 1);
	return CONF_PASS;
}

/*
 * Equal priorities: SCHED_FIFO keeps the CPU until it yields, SCHED_RR gives
 * it up at the end of its turn, and a higher one takes it at once.
 */
int sched_rt_equal_priority(void)
{
	volatile long *turns = shared_counter();
	long before;
	long pid;

	EXPECT(turns != 0, 1);
	EXPECT(pin_here(), 0);
	EXPECT(set_policy(0, POL_FIFO, 10), 0);
	OK(pid, start_spinner(POL_RR, 10, turns));
	spin_ms(ALONE_MS);
	EXPECT(*turns, 0);
	/*
	 * The child sets its policy, which puts it last; the next time it runs
	 * a whole turn, and then this one goes on.
	 */
	EXPECT(S0(SYS_sched_yield), 0);
	EXPECT(S0(SYS_sched_yield), 0);
	before = *turns;
	EXPECT(before > 0, 1);
	spin_ms(ALONE_MS);
	EXPECT(*turns - before, 0);

	EXPECT(set_policy(0, POL_RR, 10), 0);
	spin_ms(ALONE_MS);
	EXPECT(*turns > before, 1);

	EXPECT(set_policy(0, POL_RR, 11), 0);
	before = *turns;
	spin_ms(ALONE_MS / 2);
	EXPECT(*turns - before, 0);
	EXPECT(end_child(pid), 1);
	return CONF_PASS;
}

static volatile long *cpu_limit_signals;

static void on_cpu_limit(int sig)
{
	(void)sig;
	(*cpu_limit_signals)++;
}

/*
 * RLIMIT_RTTIME: a real-time task that does not sleep gets SIGXCPU at the
 * soft limit, which grows a second each time, and dies at the hard one.
 */
int sched_rttime_kills(void)
{
	struct rlimit lim = { 200000, 1500000 };
	volatile long *seen = shared_counter();
	long start;
	int status = 0;
	long pid;

	EXPECT(seen != 0, 1);
	cpu_limit_signals = seen;
	start = rt_now_ms();
	OK(pid, rt_fork());
	if (pid == 0)
	{
		if (rt_sigaction(SIGXCPU, on_cpu_limit, 0, 0) != 0 ||
		    S2(SYS_setrlimit, RLIMIT_RTTIME, &lim) != 0 ||
		    set_policy(0, POL_RR, 10) != 0)
			rt_exit(1);
		while (*seen == 0 && rt_now_ms() - start < WAIT_MS / 2)
			;
		seen[1] = rt_now_ms() - start;
		S2(SYS_getrlimit, RLIMIT_RTTIME, &lim);
		seen[2] = (long)lim.rlim_cur;
		while (rt_now_ms() - start < WAIT_MS / 2)
			;
		rt_exit(2);
	}
	EXPECT(conf_child_status(pid, &status, WAIT_MS), pid);
	EXPECT(status, SIGKILL);
	EXPECT(seen[0], 2);
	rt_diag("ms to the first signal", seen[1]);
	EXPECT(seen[1] >= 200, 1);
	EXPECT(seen[2], 1200000);
	EXPECT(rt_now_ms() - start >= 1500, 1);
	return CONF_PASS;
}

/* 0, or the step where the time counted was not that since the last sleep. */
static int rttime_steps(volatile long *seen)
{
	struct rlimit lim = { 200000, RLIM_INFINITY };
	long end;
	int i;

	if (rt_sigaction(SIGXCPU, on_cpu_limit, 0, 0) != 0 ||
	    S2(SYS_setrlimit, RLIMIT_RTTIME, &lim) != 0)
		return 1;
	spin_ms(400);
	if (*seen != 0 || set_policy(0, POL_FIFO, 10) != 0)
		return 2;
	for (i = 0; i < 5; i++)
	{
		spin_ms(100);
		rt_sleep_ms(5);
	}
	if (*seen != 0)
		return 3;
	/* sched_yield(2) is no sleep. */
	end = rt_now_ms() + 500;
	while (rt_now_ms() < end)
		S0(SYS_sched_yield);
	return *seen == 1 ? 0 : 4;
}

/* Only a real-time task counts, and a sleep starts the count again. */
int sched_rttime_since_sleep(void)
{
	int status = 0;
	long pid;

	cpu_limit_signals = shared_counter();
	EXPECT(cpu_limit_signals != 0, 1);
	OK(pid, rt_fork());
	if (pid == 0)
		rt_exit(rttime_steps(cpu_limit_signals));
	EXPECT(conf_child_status(pid, &status, WAIT_MS), pid);
	EXPECT(status, 0);
	return CONF_PASS;
}

static long sysctl_write(const char *path, const char *text)
{
	long fd = S3(SYS_openat, AT_FDCWD, path, 1 /* O_WRONLY */);
	long rc;

	if (fd < 0)
		return fd;
	rc = S3(SYS_write, fd, text, rt_strlen(text));
	S1(SYS_close, fd);
	return rc < 0 ? rc : 0;
}

/* The number in the file, -1000 without it. */
static long sysctl_read(const char *path)
{
	char buf[32];
	long fd = S3(SYS_openat, AT_FDCWD, path, 0);
	long len;

	if (fd < 0)
		return -1000;
	len = S3(SYS_read, fd, buf, sizeof(buf) - 1);
	S1(SYS_close, fd);
	if (len <= 1 || buf[len - 1] != '\n')
		return -1000;
	buf[len] = '\0';
	return buf[0] == '-' ? -rt_atol(buf + 1) : rt_atol(buf);
}

static int sysctl_steps(void)
{
	struct timespec ts = { 0 };

	EXPECT(sysctl_read(RT_PERIOD), 1000000);
	EXPECT(sysctl_read(RT_RUNTIME), 950000);
	EXPECT(sysctl_read(RR_SLICE), 100);

	EXPECT_ERR(sysctl_write(RT_PERIOD, "0"), EINVAL);
	EXPECT_ERR(sysctl_write(RT_PERIOD, "-1"), EINVAL);
	EXPECT_ERR(sysctl_write(RT_PERIOD, "2147483648"), EINVAL);
	EXPECT_ERR(sysctl_write(RT_PERIOD, "949999"), EINVAL);
	EXPECT_ERR(sysctl_write(RT_PERIOD, "x"), EINVAL);
	EXPECT_ERR(sysctl_write(RT_RUNTIME, "-2"), EINVAL);
	EXPECT_ERR(sysctl_write(RT_RUNTIME, "1000001"), EINVAL);
	EXPECT(sysctl_read(RT_PERIOD), 1000000);
	EXPECT(sysctl_read(RT_RUNTIME), 950000);
	EXPECT(sysctl_write(RT_RUNTIME, "-1\n"), 0);
	EXPECT(sysctl_read(RT_RUNTIME), -1);
	EXPECT(sysctl_write(RT_PERIOD, "500000\n"), 0);
	EXPECT(sysctl_read(RT_PERIOD), 500000);
	EXPECT_ERR(sysctl_write(RT_RUNTIME, "500001"), EINVAL);
	EXPECT(sysctl_write(RT_RUNTIME, "500000"), 0);

	EXPECT(sysctl_write(RR_SLICE, "30\n"), 0);
	EXPECT(sysctl_read(RR_SLICE), 30);
	EXPECT(set_policy(0, POL_RR, 10), 0);
	EXPECT(S2(SYS_sched_rr_get_interval, 0, &ts), 0);
	EXPECT(ts.tv_nsec, 30000000);
	EXPECT(sysctl_write(RR_SLICE, "-5"), 0);
	EXPECT(sysctl_read(RR_SLICE), 100);
	return CONF_PASS;
}

/* What the machine started with, whatever a case left. */
static void sysctl_restore(void)
{
	sysctl_write(RT_RUNTIME, "-1");
	sysctl_write(RT_PERIOD, "1000000");
	sysctl_write(RT_RUNTIME, "950000");
	sysctl_write(RR_SLICE, "0");
}

/* /proc/sys/kernel/sched_r{t,r}_*: the values, and those Linux refuses. */
int sched_rt_sysctl_files(void)
{
	int rc = sysctl_steps();

	sysctl_restore();
	return rc;
}

static int bandwidth_steps(void)
{
	volatile long *turns = shared_counter();
	long before;
	long used;
	long pid;

	EXPECT(turns != 0, 1);
	EXPECT(pin_here(), 0);
	EXPECT(set_policy(0, POL_FIFO, 10), 0);
	OK(pid, start_spinner(POL_NORMAL, 0, turns));
	rt_sleep_ms(50);

	/* 40 ms of each 100 for others. */
	EXPECT(sysctl_write(RT_RUNTIME, "60000"), 0);
	EXPECT(sysctl_write(RT_PERIOD, "100000"), 0);
	used = cpu_ms(clock_of(pid));
	spin_ms(1000);
	used = cpu_ms(clock_of(pid)) - used;
	rt_diag("ms of 1000 the other task ran", used);
	EXPECT(used >= 300 && used <= 500, 1);

	/* No limit: at most what it runs while this one waits for a lock. */
	EXPECT(sysctl_write(RT_RUNTIME, "-1"), 0);
	used = cpu_ms(clock_of(pid));
	spin_ms(1500);
	used = cpu_ms(clock_of(pid)) - used;
	EXPECT(used <= 10, 1);
	EXPECT(end_child(pid), 1);

	/* Short turns: both of the same priority run in 100 ms. */
	EXPECT(sysctl_write(RR_SLICE, "10"), 0);
	EXPECT(set_policy(0, POL_RR, 10), 0);
	OK(pid, start_spinner(POL_RR, 10, turns));
	spin_ms(60);
	before = *turns;
	spin_ms(60);
	EXPECT(*turns > before, 1);
	EXPECT(end_child(pid), 1);
	return CONF_PASS;
}

/* The scheduler obeys what is written there. */
int sched_rt_sysctl_obeyed(void)
{
	int rc = bandwidth_steps();

	sysctl_restore();
	return rc;
}

/*
 * A child with this policy that counts @turns on the CPUs of @mask. Once
 * *@stop is set it does what @then says.
 */
static long start_on(unsigned long mask, long policy, int priority,
		     volatile long *turns, volatile long *stop, enum then then)
{
	long pid = rt_fork();

	if (pid != 0)
		return pid;
	S5(SYS_prctl, 1 /* PR_SET_PDEATHSIG */, SIGKILL, 0, 0, 0);
	if (set_policy(0, policy, priority) != 0 ||
	    S3(SYS_sched_setaffinity, 0, sizeof(mask), &mask) != 0)
		rt_exit(1);
	while (!*stop)
		(*turns)++;
	if (then == THEN_EXIT)
		rt_exit(0);
	if (then == THEN_SLEEP)
		rt_sleep_ms(WAIT_MS);
	if (then == THEN_LEAVE)
		S3(SYS_sched_setaffinity, 0, sizeof(leave_mask), &leave_mask);
	set_policy(0, POL_NORMAL, 0);
	for (;;)
		;
}

/*
 * Two CPUs run a real-time task each and a third one, less important, waits
 * behind the second. When the first CPU has nothing as important left, it
 * takes the one that waits.
 */
static int waiting_task_moves(enum then then)
{
	volatile long *word = shared_counter();
	unsigned long mask = 0;
	unsigned long first;
	unsigned long second;
	long pid[4];
	int status = 0;

	EXPECT(word != 0, 1);
	EXPECT(S3(SYS_sched_getaffinity, 0, sizeof(mask), &mask) > 0, 1);
	first = mask & -mask;
	mask &= ~first;
	second = mask & -mask;
	mask &= ~second;
	if (!mask)
		return CONF_TCONF;
	EXPECT(S3(SYS_sched_setaffinity, 0, sizeof(mask), &mask), 0);
	leave_mask = mask;

	/* Something else to run there, so that its CPU is not idle. */
	OK(pid[0], start_on(first, POL_NORMAL, 0, &word[0], &word[7], THEN_SLEEP));
	rt_sleep_ms(50);
	OK(pid[1], start_on(first, POL_FIFO, 50, &word[1], &word[6], then));
	OK(pid[2], start_on(second, POL_FIFO, 20, &word[2], &word[7], THEN_SLEEP));
	rt_sleep_ms(50);
	EXPECT(word[0] > 0 && word[1] > 0 && word[2] > 0, 1);
	OK(pid[3], start_on(first | second, POL_FIFO, 10, &word[3], &word[7],
			    THEN_SLEEP));
	rt_sleep_ms(200);
	EXPECT(word[3], 0);
	word[6] = 1;
	rt_sleep_ms(200);
	EXPECT(word[3] > 0, 1);
	EXPECT(end_child(pid[3]), 1);
	EXPECT(end_child(pid[2]), 1);
	S2(SYS_kill, pid[1], SIGKILL);
	EXPECT(conf_child_status(pid[1], &status, WAIT_MS), pid[1]);
	EXPECT(status, then == THEN_EXIT ? 0 : SIGKILL);
	EXPECT(end_child(pid[0]), 1);
	return CONF_PASS;
}

int sched_rt_pulled_on_sleep(void)
{
	return waiting_task_moves(THEN_SLEEP);
}

int sched_rt_pulled_on_lower(void)
{
	return waiting_task_moves(THEN_LOWER);
}

int sched_rt_pulled_on_exit(void)
{
	return waiting_task_moves(THEN_EXIT);
}

int sched_rt_pulled_on_leave(void)
{
	return waiting_task_moves(THEN_LEAVE);
}

static int spin_thread(void *arg)
{
	(void)arg;
	for (;;)
		;
	return 0;
}

/*
 * RLIMIT_CPU: SIGXCPU when the process has run for the soft limit, all its
 * threads together, and a second later again; SIGKILL at the hard one.
 */
int rlimit_cpu_kills(void)
{
	static char stack[8192] __attribute__((aligned(16)));
	struct rlimit lim = { 1, 3 };
	volatile long *seen = shared_counter();
	struct timespec used;
	int status = 0;
	long pid;

	EXPECT(seen != 0, 1);
	cpu_limit_signals = seen;
	OK(pid, rt_fork());
	if (pid == 0)
	{
		if (rt_sigaction(SIGXCPU, on_cpu_limit, 0, 0) != 0 ||
		    S2(SYS_setrlimit, RLIMIT_CPU, &lim) != 0 ||
		    rt_clone_fn(THREAD_FLAGS,
				stack + sizeof(stack), spin_thread, 0) < 0)
			rt_exit(1);
		while (*seen == 0)
			;
		S2(SYS_clock_gettime, CLOCK_PROCESS_CPUTIME_ID, &used);
		seen[1] = used.tv_sec * 1000 + used.tv_nsec / 1000000;
		S2(SYS_getrlimit, RLIMIT_CPU, &lim);
		seen[2] = (long)lim.rlim_cur;
		for (;;)
			;
	}
	EXPECT(conf_child_status(pid, &status, WAIT_MS), pid);
	EXPECT(status, SIGKILL);
	EXPECT(seen[0], 2);
	rt_diag("ms of CPU at the first signal", seen[1]);
	CHECK(seen[1] >= 900 && seen[1] < 1500);
	EXPECT(seen[2], 2);

	/* Without a handler the soft limit ends it. */
	OK(pid, rt_fork());
	if (pid == 0)
	{
		lim.rlim_cur = 1;
		lim.rlim_max = RLIM_INFINITY;
		S2(SYS_setrlimit, RLIMIT_CPU, &lim);
		for (;;)
			;
	}
	EXPECT(conf_child_status(pid, &status, WAIT_MS), pid);
	EXPECT(status & 0x7f, SIGXCPU);
	return CONF_PASS;
}
