/**
 * IR0 Kernel — Core system software
 * Copyright (C) 2026  Iván Rodriguez
 *
 * File: fork_kill_storm.c
 * Description: LTP fcntl14 under its timeout, without LTP: a process group
 *              leader forks short-lived children in a loop and the test
 *              SIGKILLs the whole group mid-storm, round after round. A
 *              kill that lands while a fork is still pending must end the
 *              group; the system keeps running and every round's leader
 *              reports WIFSIGNALED(SIGKILL).
 */

/* SPDX-License-Identifier: GPL-3.0-only */

#ifdef IR0_SELFTEST_NOLIBC
#include "ir0/nolibc.h"
#define SYS_setpgid 154
#define WNOHANG 1
#else
#include <signal.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>
#endif

#include "ir0/ksft.h"

#define STORM_ROUNDS 48
#define STORM_SIGKILL 9

static void storm_sleep_ms(long ms)
{
	struct timespec ts = { ms / 1000, (ms % 1000) * 1000000L };

	nanosleep(&ts, 0);
}

static int storm_setpgid(int pid, int pgid)
{
#ifdef IR0_SELFTEST_NOLIBC
	return (int)syscall(SYS_setpgid, pid, pgid);
#else
	return setpgid(pid, pgid);
#endif
}

/* The group leader: fork, let the child exit, reap it, forever. */
static void storm_leader(void)
{
	int status;
	int pid;

	storm_setpgid(0, 0);
	for (;;)
	{
		pid = fork();
		if (pid == 0)
			_exit(0);
		if (pid > 0)
			wait4(pid, &status, 0, 0);
	}
}

/* One round: start a storm, kill its group after @ms, reap everything. */
static int storm_round(long ms)
{
	int status = 0;
	int leader;
	int r;

	leader = fork();
	if (leader == 0)
		storm_leader();
	if (leader < 0)
		return 0;
	storm_setpgid(leader, leader);
	storm_sleep_ms(ms);
	if (kill(-leader, STORM_SIGKILL) != 0)
		return 0;
	r = wait4(leader, &status, 0, 0);
	/* Children orphaned by the kill come to us (init): drain them. */
	while (wait4(-1, 0, WNOHANG, 0) > 0)
		;
	return r == leader && (status & 0x7f) == STORM_SIGKILL;
}

int main(void)
{
	int ok = 1;
	int i;

	ksft_set_plan(1);
	for (i = 0; i < STORM_ROUNDS && ok; i++)
		ok = storm_round(5 + (i * 7) % 40);
	ksft_print_num("rounds", i);
	ksft_test_result(ok && i == STORM_ROUNDS, "group_kill_mid_fork_storm");
	storm_sleep_ms(1000); /* As init, let the console drain before the exit. */
	return ksft_exit();
}
