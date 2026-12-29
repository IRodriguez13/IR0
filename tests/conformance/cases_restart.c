/* SPDX-License-Identifier: GPL-3.0-only */
/**
 * IR0 Kernel — Conformance suite
 * Copyright (C) 2026  Iván Rodriguez
 *
 * File: cases_restart.c
 * Description: Waits with a time that a stop interrupts: they go on until the
 *              same end, by restart_syscall(2) (signal(7)).
 */

#include "conf.h"
#include <linux/futex.h>
#include <poll.h>
#include <signal.h>
#include <sys/mman.h>
#include <sys/wait.h>

#define PG 4096UL
#define WAIT_MS 10000L
/* The wait, and when it is stopped and goes on. A whole new one ends at 1100. */
#define SLEEP_MS 600
#define STOP_AT_MS 200
#define STOPPED_MS 300
#define LATE_MS 1000
#define NS_MS 1000000L

struct shared
{
	int word;
	int pipe[2];
};

static volatile int g_hits;
static struct shared *g_shared;

static void on_signal(int sig)
{
	(void)sig;
	g_hits++;
}

/* Run @wait in a child that is stopped twice meanwhile: its exit status. */
static int run_stopped(int (*wait)(void), void (*while_stopped)(void))
{
	int status = 0;
	long pid;
	int i;

	OK(pid, rt_fork());
	if (pid == 0)
		rt_exit(wait());
	for (i = 0; i < 2; i++)
	{
		rt_sleep_ms(STOP_AT_MS / 2);
		EXPECT(S2(SYS_kill, pid, SIGSTOP), 0);
		EXPECT(S4(SYS_wait4, pid, &status, WUNTRACED, 0), pid);
		CHECK((status & 0xff) == 0x7f);
		rt_sleep_ms(STOPPED_MS / 2);
		if (i == 1 && while_stopped)
			while_stopped();
		EXPECT(S2(SYS_kill, pid, SIGCONT), 0);
	}
	EXPECT(conf_child_status(pid, &status, WAIT_MS), pid);
	rt_diag("status", status);
	EXPECT(status, 0);
	return CONF_PASS;
}

/* @got is @want, and it came at the end of the wait that began at @start. */
static int ends_in_time(long got, long want, long start)
{
	const long ms = rt_now_ms() - start;

	rt_diag("result", got);
	rt_diag("ms", ms);
	return got == want && ms >= SLEEP_MS && ms < LATE_MS ? 0 : 1;
}

static int wait_nanosleep(void)
{
	struct timespec req = { 0, SLEEP_MS * NS_MS };
	struct timespec rem = { 77, 0 };
	const long start = rt_now_ms();
	const long r = S2(SYS_nanosleep, &req, &rem);

	/* What the last stop left there. */
	if (rem.tv_sec != 0 || rem.tv_nsec >= SLEEP_MS * NS_MS)
		return 2;
	return ends_in_time(r, 0, start);
}

static int wait_futex(void)
{
	struct timespec req = { 0, SLEEP_MS * NS_MS };
	const long start = rt_now_ms();

	return ends_in_time(S6(SYS_futex, &g_shared->word, FUTEX_WAIT, 0, &req, 0, 0),
			    -ETIMEDOUT, start);
}

/* The word changed while the task was stopped: nobody has to wake it. */
static int wait_futex_changed(void)
{
	struct timespec req = { 5, 0 };

	return S6(SYS_futex, &g_shared->word, FUTEX_WAIT, 0, &req, 0, 0) == -EAGAIN ?
		       0 : 1;
}

static void change_word(void)
{
	*(volatile int *)&g_shared->word = 1;
}

/* arm64 has no poll(2): ppoll(2) is another call. */
#ifdef SYS_poll
static int wait_poll_nothing(void)
{
	const long start = rt_now_ms();

	return ends_in_time(S3(SYS_poll, 0, 0, SLEEP_MS), 0, start);
}

static int wait_poll_pipe(void)
{
	struct pollfd pfd = { .fd = g_shared->pipe[0], .events = POLLIN };
	const long start = rt_now_ms();

	return ends_in_time(S3(SYS_poll, &pfd, 1, SLEEP_MS), 0, start);
}

static int wait_poll_for_ever(void)
{
	struct pollfd pfd = { .fd = g_shared->pipe[0], .events = POLLIN };

	return S3(SYS_poll, &pfd, 1, -1) == 1 && pfd.revents == POLLIN ? 0 : 1;
}

static void write_pipe(void)
{
	S3(SYS_write, g_shared->pipe[1], "x", 1);
}
#endif

/* These have the time left written over the one they were given. */
static int wait_ppoll(void)
{
	struct pollfd pfd = { .fd = g_shared->pipe[0], .events = POLLIN };
	struct timespec ts = { 0, SLEEP_MS * NS_MS };
	const long start = rt_now_ms();
	const long r = S5(SYS_ppoll, &pfd, 1, &ts, 0, 8);

	return ts.tv_sec != 0 || ts.tv_nsec != 0 ? 2 :
						   ends_in_time(r, 0, start);
}

static int wait_pselect(void)
{
	struct timespec ts = { 0, SLEEP_MS * NS_MS };
	const long start = rt_now_ms();
	const long r = S6(SYS_pselect6, 0, 0, 0, 0, &ts, 0);

	return ts.tv_sec != 0 || ts.tv_nsec != 0 ? 2 :
						   ends_in_time(r, 0, start);
}

/* Where the time left cannot be written the call cannot be made again. */
static int wait_pselect_read_only(void)
{
	struct timespec *ts = (struct timespec *)g_shared;

	ts->tv_sec = 5;
	ts->tv_nsec = 0;
	if (S3(SYS_mprotect, g_shared, PG, PROT_READ) != 0)
		return 1;
	return S6(SYS_pselect6, 0, 0, 0, 0, ts, 0) == -EINTR ? 0 : 2;
}

#ifdef SYS_select
static int wait_select(void)
{
	struct timeval tv = { 0, SLEEP_MS * 1000 };
	const long start = rt_now_ms();
	const long r = S5(SYS_select, 0, 0, 0, 0, &tv);

	return tv.tv_sec != 0 || tv.tv_usec != 0 ? 2 :
						   ends_in_time(r, 0, start);
}
#endif

static int make_shared(void)
{
	long page;

	OK(page, S6(SYS_mmap, 0, PG, PROT_READ | PROT_WRITE,
		    MAP_SHARED | MAP_ANONYMOUS, -1, 0));
	g_shared = (struct shared *)page;
	EXPECT(S2(SYS_pipe2, g_shared->pipe, 0), 0);
	return CONF_PASS;
}

int restart_nanosleep_after_stop(void)
{
	EXPECT(run_stopped(wait_nanosleep, 0), CONF_PASS);
	return CONF_PASS;
}

int restart_futex_after_stop(void)
{
	EXPECT(make_shared(), CONF_PASS);
	EXPECT(run_stopped(wait_futex, 0), CONF_PASS);
	EXPECT(run_stopped(wait_futex_changed, change_word), CONF_PASS);
	return CONF_PASS;
}

int restart_poll_after_stop(void)
{
#ifdef SYS_poll
	EXPECT(make_shared(), CONF_PASS);
	EXPECT(run_stopped(wait_poll_nothing, 0), CONF_PASS);
	EXPECT(run_stopped(wait_poll_pipe, 0), CONF_PASS);
	EXPECT(run_stopped(wait_poll_for_ever, write_pipe), CONF_PASS);
	return CONF_PASS;
#else
	return CONF_TCONF;
#endif
}

int restart_select_after_stop(void)
{
	EXPECT(make_shared(), CONF_PASS);
	EXPECT(run_stopped(wait_ppoll, 0), CONF_PASS);
	EXPECT(run_stopped(wait_pselect, 0), CONF_PASS);
#ifdef SYS_select
	EXPECT(run_stopped(wait_select, 0), CONF_PASS);
#endif
	return CONF_PASS;
}

/* A signal for @parent in 100 ms, from a child. */
static long signal_soon(long parent)
{
	long pid = rt_fork();

	if (pid == 0)
	{
		rt_sleep_ms(100);
		rt_exit(S2(SYS_kill, parent, SIGUSR1) == 0 ? 0 : 1);
	}
	return pid;
}

/*
 * With a handler they end in EINTR, SA_RESTART or not, and there is nothing to
 * go on with: neither for the program, that calls restart_syscall(2) itself,
 * nor for its child.
 */
int restart_syscall_by_hand(void)
{
	struct timespec req = { 5, 0 };
	const long self = S0(SYS_getpid);
	int status = 0;
	int word = 0;
	long pid;
	long r;

	EXPECT_ERR(S0(SYS_restart_syscall), EINTR);
	OK(r, rt_sigaction(SIGUSR1, on_signal, SA_RESTART, 0));
	OK(pid, signal_soon(self));
	EXPECT_ERR(S2(SYS_nanosleep, &req, 0), EINTR);
	EXPECT(g_hits, 1);
	EXPECT_ERR(S0(SYS_restart_syscall), EINTR);
	EXPECT(conf_child_status(pid, &status, WAIT_MS), pid);
	OK(pid, signal_soon(self));
	EXPECT_ERR(S6(SYS_futex, &word, FUTEX_WAIT, 0, &req, 0, 0), EINTR);
	EXPECT_ERR(S0(SYS_restart_syscall), EINTR);
	EXPECT(conf_child_status(pid, &status, WAIT_MS), pid);
#ifdef SYS_poll
	OK(pid, signal_soon(self));
	EXPECT_ERR(S3(SYS_poll, 0, 0, 5000), EINTR);
	EXPECT_ERR(S0(SYS_restart_syscall), EINTR);
	EXPECT(conf_child_status(pid, &status, WAIT_MS), pid);
#endif
	/* With what was left of the 5 s; and not at all without a place. */
	OK(pid, signal_soon(self));
	EXPECT_ERR(S5(SYS_ppoll, 0, 0, &req, 0, 8), EINTR);
	CHECK(req.tv_sec == 4 && req.tv_nsec > 0);
	EXPECT(conf_child_status(pid, &status, WAIT_MS), pid);
	EXPECT(make_shared(), CONF_PASS);
	OK(pid, signal_soon(self));
	EXPECT(wait_pselect_read_only(), 0);
	EXPECT(conf_child_status(pid, &status, WAIT_MS), pid);
	OK(pid, rt_fork());
	if (pid == 0)
		rt_exit(S0(SYS_restart_syscall) == -EINTR ? 0 : 1);
	EXPECT(conf_child_status(pid, &status, WAIT_MS), pid);
	EXPECT(status, 0);
	return CONF_PASS;
}
