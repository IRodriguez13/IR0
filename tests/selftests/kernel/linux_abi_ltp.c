/**
 * IR0 Kernel — Core system software
 * Copyright (C) 2026  Iván Rodriguez
 *
 * File: linux_abi_ltp.c
 * Description: Selftest: Linux ABI divergences found by the LTP syscalls
 *              set (Documentation/ai_driven_dev/ltp-baseline.md). One case
 *              per fixed bug; each passes on Linux and on IR0. Run by
 *              make ir0-selftest-ltp-abi-{x86,arm64}.
 */

/* SPDX-License-Identifier: GPL-3.0-only */

#include "conf.h"

#include <dirent.h>
#include <sched.h>
#include <sys/mman.h>
#include <sys/resource.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <sys/utsname.h>
#include <sys/wait.h>
#include <time.h>
#include <sys/ioctl.h>
#include <sys/select.h>
#include <sys/uio.h>
#include <sys/socket.h>
#include <poll.h>

#ifndef SYS_fchmodat2
#define SYS_fchmodat2 452
#endif
#ifndef SYS_faccessat2
#define SYS_faccessat2 439
#endif

#define WAIT_MS 5000L
/* A register value no caller of a three-argument syscall clears. */
#define STALE_ARG 0x5a5a5a5aL

static long mode_of(const char *path)
{
	struct stat st;

	if (S4(SYS_newfstatat, AT_FDCWD, path, &st, 0) != 0)
		return -1;
	return (long)(st.st_mode & 07777);
}

/*
 * fchmodat(2) takes three arguments (fs/open.c); musl's chmod() on arm64
 * issues it with whatever the fourth register holds. Flags belong to
 * fchmodat2(2).
 */
int ltp_fchmodat_ignores_fourth_arg(void)
{
	long fd = conf_creat("f", 0);

	CHECK(fd >= 0);
	EXPECT(S4(SYS_fchmodat, AT_FDCWD, "f", 0640, STALE_ARG), 0);
	EXPECT(mode_of("f"), 0640);
	EXPECT(S4(SYS_fchmodat2, AT_FDCWD, "f", 0600, 0), 0);
	EXPECT(mode_of("f"), 0600);
	EXPECT_ERR(S4(SYS_fchmodat2, AT_FDCWD, "f", 0600, STALE_ARG), EINVAL);
	return CONF_PASS;
}

/* faccessat(2) has three arguments too; AT_EACCESS needs faccessat2(2). */
int ltp_faccessat_ignores_fourth_arg(void)
{
	long fd = conf_creat("f", 0);

	CHECK(fd >= 0);
	EXPECT(S4(SYS_faccessat, AT_FDCWD, "f", R_OK | W_OK, STALE_ARG), 0);
	EXPECT(S4(SYS_faccessat2, AT_FDCWD, "f", R_OK, AT_EACCESS), 0);
	EXPECT_ERR(S4(SYS_faccessat2, AT_FDCWD, "f", R_OK, STALE_ARG), EINVAL);
	return CONF_PASS;
}

/*
 * open(O_DIRECTORY) of a FIFO is ENOTDIR from the lookup (fs/namei.c
 * do_open()), before the FIFO open waits for a writer. LTP's tst_rmdir()
 * probes every entry that way.
 */
int ltp_open_directory_fifo_enotdir(void)
{
	long pid;
	int status = 0;

	EXPECT(S4(SYS_mknodat, AT_FDCWD, "p", S_IFIFO | 0600, 0), 0);
	OK(pid, rt_fork());
	if (pid == 0)
	{
		long r = S4(SYS_openat, AT_FDCWD, "p",
			    O_RDONLY | O_DIRECTORY | O_NOFOLLOW, 0);

		rt_exit(r == -ENOTDIR ? 0 : 1);
	}
	EXPECT(conf_child_status(pid, &status, WAIT_MS), pid);
	CHECK(RT_EXITED(status) && RT_EXITCODE(status) == 0);
	return CONF_PASS;
}

static volatile int g_alarm;

static void on_alarm(int sig)
{
	(void)sig;
	g_alarm = 1;
}

#if defined(__x86_64__)
#define SPIN_REGS 12
/* Every GPR the compiler lets an asm statement own, rsp/rbp and the two
 * operand registers aside. */
static void spin_with_regs(const volatile int *flag, unsigned long *out)
{
	__asm__ volatile(
		"mov $0x1001, %%rax\n\tmov $0x1002, %%rbx\n\t"
		"mov $0x1003, %%rcx\n\tmov $0x1004, %%rdx\n\t"
		"mov $0x1005, %%rsi\n\tmov $0x1006, %%rdi\n\t"
		"mov $0x1007, %%r8\n\tmov $0x1008, %%r9\n\t"
		"mov $0x1009, %%r10\n\tmov $0x100a, %%r11\n\t"
		"mov $0x100b, %%r12\n\tmov $0x100c, %%r13\n"
		"1:\tcmpl $0, (%[f])\n\tje 1b\n\t"
		"mov %%rax, 0(%[o])\n\tmov %%rbx, 8(%[o])\n\t"
		"mov %%rcx, 16(%[o])\n\tmov %%rdx, 24(%[o])\n\t"
		"mov %%rsi, 32(%[o])\n\tmov %%rdi, 40(%[o])\n\t"
		"mov %%r8, 48(%[o])\n\tmov %%r9, 56(%[o])\n\t"
		"mov %%r10, 64(%[o])\n\tmov %%r11, 72(%[o])\n\t"
		"mov %%r12, 80(%[o])\n\tmov %%r13, 88(%[o])\n"
		:
		: [f] "r"(flag), [o] "r"(out)
		: "rax", "rbx", "rcx", "rdx", "rsi", "rdi", "r8", "r9", "r10",
		  "r11", "r12", "r13", "memory", "cc");
}
#else
#define SPIN_REGS 16
static void spin_with_regs(const volatile int *flag, unsigned long *out)
{
	__asm__ volatile(
		"mov x0, #0x1001\n\tmov x1, #0x1002\n\tmov x2, #0x1003\n\t"
		"mov x3, #0x1004\n\tmov x4, #0x1005\n\tmov x5, #0x1006\n\t"
		"mov x6, #0x1007\n\tmov x7, #0x1008\n\tmov x8, #0x1009\n\t"
		"mov x9, #0x100a\n\tmov x10, #0x100b\n\tmov x11, #0x100c\n\t"
		"mov x12, #0x100d\n\tmov x13, #0x100e\n\tmov x14, #0x100f\n\t"
		"mov x15, #0x1010\n"
		"1:\tldr w16, [%[f]]\n\tcbz w16, 1b\n\t"
		"stp x0, x1, [%[o], #0]\n\tstp x2, x3, [%[o], #16]\n\t"
		"stp x4, x5, [%[o], #32]\n\tstp x6, x7, [%[o], #48]\n\t"
		"stp x8, x9, [%[o], #64]\n\tstp x10, x11, [%[o], #80]\n\t"
		"stp x12, x13, [%[o], #96]\n\tstp x14, x15, [%[o], #112]\n"
		:
		: [f] "r"(flag), [o] "r"(out)
		: "x0", "x1", "x2", "x3", "x4", "x5", "x6", "x7", "x8", "x9",
		  "x10", "x11", "x12", "x13", "x14", "x15", "x16", "memory",
		  "cc");
}
#endif

/*
 * A handler that runs on the tick and returns leaves every register of
 * the interrupted code as it was (LTP times03 spins in rcx on x86_64).
 */
int ltp_irq_signal_keeps_registers(void)
{
	static unsigned long regs[SPIN_REGS];
	struct itimerval it;
	int i;

	rt_fill(&it, 0, sizeof(it));
	it.it_value.tv_usec = 100000;
	g_alarm = 0;
	EXPECT(rt_sigaction(SIGALRM, on_alarm, 0, 0), 0);
	EXPECT(S3(SYS_setitimer, ITIMER_REAL, &it, 0), 0);
	spin_with_regs(&g_alarm, regs);
	for (i = 0; i < SPIN_REGS; i++)
		EXPECT(regs[i], 0x1001UL + (unsigned long)i);
	return CONF_PASS;
}

/*
 * A child that stops itself reports the stop to a parent already asleep
 * in wait4(WUNTRACED); SIGCONT resumes it and its exit is reported next.
 */
static int self_stop_protocol(void)
{
	long kid = rt_fork();
	int st = 0;

	if (kid < 0)
		return 10;
	if (kid == 0)
	{
		rt_sleep_ms(100);
		S2(SYS_kill, S0(SYS_getpid), SIGSTOP);
		rt_exit(3);
	}
	if (S4(SYS_wait4, kid, &st, WUNTRACED, 0) != kid)
		return 11;
	if (!WIFSTOPPED(st) || WSTOPSIG(st) != SIGSTOP)
		return 12;
	if (S2(SYS_kill, kid, SIGCONT) != 0)
		return 13;
	if (S4(SYS_wait4, kid, &st, WUNTRACED, 0) != kid)
		return 14;
	if (!WIFEXITED(st) || WEXITSTATUS(st) != 3)
		return 15;
	return 0;
}

int ltp_wait_untraced_self_stop(void)
{
	long pid;
	int status = 0;

	OK(pid, rt_fork());
	if (pid == 0)
		rt_exit(self_stop_protocol());
	EXPECT(conf_child_status(pid, &status, WAIT_MS), pid);
	CHECK(RT_EXITED(status));
	EXPECT(RT_EXITCODE(status), 0);
	return CONF_PASS;
}

/*
 * utimensat(2) on tmpfs sets the modification time; NULL times means now
 * (LTP's SAFE_TOUCH() on its tmpfs temporary directory).
 */
int ltp_utimensat_tmpfs(void)
{
	struct timespec ts[2];
	struct stat st;
	long fd;
	long rc;

	EXPECT(S3(SYS_mkdirat, AT_FDCWD, "m", 0755), 0);
	EXPECT(S5(SYS_mount, "tmpfs", "m", "tmpfs", 0, 0), 0);
	OK(fd, S4(SYS_openat, AT_FDCWD, "m/f", O_CREAT | O_WRONLY, 0644));
	S1(SYS_close, fd);
	rt_fill(ts, 0, sizeof(ts));
	ts[0].tv_sec = 1000;
	ts[1].tv_sec = 2000;
	rc = S4(SYS_utimensat, AT_FDCWD, "m/f", ts, 0);
	if (rc == 0)
		rc = S4(SYS_newfstatat, AT_FDCWD, "m/f", &st, 0);
	if (rc == 0 && st.st_mtime != 2000)
		rc = 1;
	if (rc == 0)
		rc = S4(SYS_utimensat, AT_FDCWD, "m/f", 0, 0);
	if (rc == 0)
		rc = S4(SYS_newfstatat, AT_FDCWD, "m/f", &st, 0);
	if (rc == 0 && st.st_mtime <= 2000)
		rc = 2;
	(void)S2(SYS_umount2, "m", 0);
	/* Not EXPECT: ENOSYS is the bug here, not a missing feature. */
	CHECK(rc == 0);
	return CONF_PASS;
}

/* clock_getres(2) answers for every clock clock_gettime(2) reads. */
int ltp_clock_getres_coarse(void)
{
	struct timespec ts;
	int id;

	for (id = CLOCK_REALTIME; id <= CLOCK_BOOTTIME; id++)
	{
		rt_fill(&ts, 0, sizeof(ts));
		CHECK(S2(SYS_clock_getres, id, &ts) == 0);
		CHECK(ts.tv_sec == 0 && ts.tv_nsec > 0);
	}
	EXPECT(S2(SYS_clock_getres, CLOCK_MONOTONIC_COARSE, 0), 0);
	EXPECT_ERR(S2(SYS_clock_getres, 64, &ts), EINVAL);
	return CONF_PASS;
}

/* get/setpriority(2) select a process group and a user too (kernel/sys.c). */
int ltp_priority_pgrp_and_user(void)
{
	long sid;

	OK(sid, S0(SYS_setsid));
	EXPECT(S3(SYS_setpriority, PRIO_PGRP, 0, 5), 0);
	/* The raw syscall returns 20 - nice. */
	EXPECT(S2(SYS_getpriority, PRIO_PROCESS, 0), 15);
	EXPECT(S2(SYS_getpriority, PRIO_PGRP, 0), 15);
	EXPECT(S2(SYS_getpriority, PRIO_PGRP, sid), 15);
	CHECK(S2(SYS_getpriority, PRIO_USER, 0) >= 15);
	EXPECT_ERR(S3(SYS_setpriority, PRIO_PGRP, 0x7fff0000, 5), ESRCH);
	EXPECT_ERR(S2(SYS_getpriority, 3, 0), EINVAL);
	return CONF_PASS;
}

static volatile int g_vtalrm;

static void on_vtalrm(int sig)
{
	(void)sig;
	g_vtalrm++;
}

/*
 * ITIMER_VIRTUAL and ITIMER_PROF count the task's CPU time and signal it
 * (LTP setitimer01/getitimer02 expect them; a bad pointer is EFAULT).
 */
int ltp_itimer_virtual_prof(void)
{
	struct itimerval it;
	struct itimerval old;
	long pid;
	int status = 0;

	rt_fill(&it, 0, sizeof(it));
	it.it_value.tv_sec = 10;
	EXPECT(S3(SYS_setitimer, ITIMER_PROF, &it, 0), 0);
	EXPECT(S2(SYS_getitimer, ITIMER_PROF, &old), 0);
	CHECK(old.it_value.tv_sec > 8 && old.it_value.tv_sec <= 10);
	rt_fill(&it, 0, sizeof(it));
	EXPECT(S3(SYS_setitimer, ITIMER_PROF, &it, 0), 0);
	EXPECT_ERR(S2(SYS_getitimer, ITIMER_VIRTUAL, (void *)-1L), EFAULT);
	EXPECT_ERR(S3(SYS_setitimer, ITIMER_VIRTUAL, &it, (void *)-1L), EFAULT);

	OK(pid, rt_fork());
	if (pid == 0)
	{
		rt_fill(&it, 0, sizeof(it));
		it.it_value.tv_usec = 20000;
		it.it_interval.tv_usec = 20000;
		if (rt_sigaction(SIGVTALRM, on_vtalrm, 0, 0) != 0 ||
		    S3(SYS_setitimer, ITIMER_VIRTUAL, &it, 0) != 0)
			rt_exit(2);
		while (g_vtalrm < 3)
			;
		rt_exit(0);
	}
	EXPECT(conf_child_status(pid, &status, WAIT_MS), pid);
	CHECK(RT_EXITED(status) && RT_EXITCODE(status) == 0);
	return CONF_PASS;
}

/*
 * A timer signal whose default action kills the running task, sent from
 * the tick, ends that task and leaves the clock running: the next child
 * dies the same way and a sleep still returns (LTP setitimer01 wedged
 * the guest when its ITIMER_REAL child died).
 */
int ltp_itimer_default_kill_from_tick(void)
{
	struct itimerval it;
	long pid;
	int status;
	int round;

	for (round = 0; round < 2; round++)
	{
		status = 0;
		OK(pid, rt_fork());
		if (pid == 0)
		{
			rt_fill(&it, 0, sizeof(it));
			it.it_value.tv_usec = 3000;
			it.it_interval.tv_usec = 3000;
			if (S3(SYS_setitimer, ITIMER_REAL, &it, 0) != 0)
				rt_exit(2);
			for (;;)
				;
		}
		EXPECT(conf_child_status(pid, &status, WAIT_MS), pid);
		CHECK(RT_SIGNALED(status) && RT_TERMSIG(status) == SIGALRM);
	}
	rt_sleep_ms(20);
	return CONF_PASS;
}

static long read_text(const char *path, char *buf, long cap)
{
	long fd = S4(SYS_openat, AT_FDCWD, path, O_RDONLY, 0);
	long n;

	if (fd < 0)
		return fd;
	n = S3(SYS_read, fd, buf, cap - 1);
	S1(SYS_close, fd);
	if (n >= 0)
		buf[n] = '\0';
	return n;
}

static int has_text(const char *hay, const char *needle)
{
	size_t n = rt_strlen(needle);

	for (; *hay; hay++)
		if (rt_memeq(hay, needle, n))
			return 1;
	return 0;
}

/*
 * uname(2) release parses like LTP's tst_parse_kver() and is at least the
 * 4.4 LTP requires; /proc/sys/kernel/osrelease and version repeat uname's
 * fields; /proc/version starts like Linux's; sysname and ostype are
 * "Linux". On IR0 (release *-ir0) the version names IR0.
 */
int ltp_uname_release_linux_compatible(void)
{
	static struct utsname u;
	static char buf[256];
	long major = 0;
	long minor = 0;
	const char *p;
	size_t len;

	/* PID 1 on Linux starts without /proc; IR0 has it mounted (EBUSY). */
	if (read_text("/proc/version", buf, sizeof(buf)) < 0)
		(void)S5(SYS_mount, "proc", "/proc", "proc", 0, 0);
	EXPECT(S1(SYS_uname, &u), 0);
	for (p = u.release; *p >= '0' && *p <= '9'; p++)
		major = major * 10 + (*p - '0');
	CHECK(*p == '.');
	for (p++; *p >= '0' && *p <= '9'; p++)
		minor = minor * 10 + (*p - '0');
	rt_diag("major", major);
	rt_diag("minor", minor);
	CHECK(major > 4 || (major == 4 && minor >= 4));
	/* LTP uname01: the Linux ABI answers as Linux; IR0 names itself in -v. */
	CHECK(rt_streq(u.sysname, "Linux"));
	if (has_text(u.release, "ir0"))
		CHECK(has_text(u.version, "IR0"));
	CHECK(read_text("/proc/sys/kernel/ostype", buf, sizeof(buf)) > 0);
	CHECK(rt_streq(buf, "Linux\n"));

	CHECK(read_text("/proc/sys/kernel/osrelease", buf, sizeof(buf)) > 0);
	len = rt_strlen(u.release);
	CHECK(rt_memeq(buf, u.release, len) && buf[len] == '\n');
	CHECK(read_text("/proc/sys/kernel/version", buf, sizeof(buf)) > 0);
	len = rt_strlen(u.version);
	CHECK(rt_memeq(buf, u.version, len) && buf[len] == '\n');
	CHECK(read_text("/proc/version", buf, sizeof(buf)) > 0);
	CHECK(rt_memeq(buf, "Linux version ", 14));
	len = rt_strlen(u.release);
	CHECK(rt_memeq(buf + 14, u.release, len) && buf[14 + len] == ' ');
	return CONF_PASS;
}

/*
 * Every task's /proc/<pid>/stat, status and statm can be read, kernel
 * threads included (an RSS walk over the kernel root they borrow killed
 * arm64; LTP's runner probes every task between tests).
 */
int ltp_proc_stat_every_task(void)
{
	static const char *const files[] = { "/stat", "/status", "/statm" };
	static char dents[4096];
	static char path[64];
	static char buf[1024];
	long dfd;
	long n;
	long pos;
	long fd;
	long tasks = 0;
	unsigned int i;

	OK(dfd, S4(SYS_openat, AT_FDCWD, "/proc", O_RDONLY | O_DIRECTORY, 0));
	while ((n = S3(SYS_getdents64, dfd, dents, sizeof(dents))) > 0)
	{
		for (pos = 0; pos < n;)
		{
			struct dirent *d = (struct dirent *)(dents + pos);

			pos += d->d_reclen;
			if (d->d_name[0] < '1' || d->d_name[0] > '9')
				continue;
			tasks++;
			for (i = 0; i < sizeof(files) / sizeof(files[0]); i++)
			{
				path[0] = '\0';
				rt_cat(path, sizeof(path), "/proc/");
				rt_cat(path, sizeof(path), d->d_name);
				rt_cat(path, sizeof(path), files[i]);
				fd = S4(SYS_openat, AT_FDCWD, path, O_RDONLY, 0);
				if (fd < 0)
					continue; /* exited meanwhile */
				(void)S3(SYS_read, fd, buf, sizeof(buf));
				S1(SYS_close, fd);
			}
		}
	}
	S1(SYS_close, dfd);
	CHECK(tasks > 1);
	return CONF_PASS;
}

#define THREAD_FLAGS (CLONE_VM | CLONE_FS | CLONE_FILES | CLONE_SIGHAND | \
		      CLONE_THREAD | CLONE_SYSVSEM)

static int g_never;
static unsigned char g_thread_stack[2][16384] __attribute__((aligned(16)));

static int sleeper(void *arg)
{
	(void)arg;
	for (;;)
		(void)S6(SYS_futex, &g_never, 0 /* FUTEX_WAIT */, 0, 0, 0, 0);
	return 0;
}

static int spinner(void *arg)
{
	(void)arg;
	for (;;)
		;
	return 0;
}

/*
 * SIGKILL to a process ends every thread of its group (Linux
 * zap_other_threads()): a thread asleep on a futex and a spinning one
 * are gone once the leader is reaped. LTP's runner kills timed-out
 * threaded tests this way, and survivors piled up across the run.
 */
/* State letter of /proc/<pid>/stat at @path, 0 when it does not exist. */
static int proc_state(const char *path)
{
	static char st[256];
	long fd = S4(SYS_openat, AT_FDCWD, path, O_RDONLY, 0);
	long n;
	long k;

	if (fd < 0)
		return 0;
	n = S3(SYS_read, fd, st, sizeof(st) - 1);
	S1(SYS_close, fd);
	if (n <= 0)
		return 0;
	st[n] = '\0';
	for (k = n - 1; k > 0 && st[k] != ')'; k--)
		;
	return st[k] == ')' && st[k + 1] == ' ' ? st[k + 2] : '?';
}

int ltp_sigkill_ends_all_threads(void)
{
	static char path[64];
	long *tids;
	long pid;
	int status = 0;
	int i;

	tids = (long *)S6(SYS_mmap, 0, 4096, PROT_READ | PROT_WRITE,
			  MAP_SHARED | MAP_ANONYMOUS, -1, 0);
	CHECK((unsigned long)tids < (unsigned long)-4095L);
	tids[0] = tids[1] = 0;
	OK(pid, rt_fork());
	if (pid == 0)
	{
		tids[0] = rt_clone_fn(THREAD_FLAGS,
				      g_thread_stack[0] + sizeof(g_thread_stack[0]),
				      sleeper, 0);
		tids[1] = rt_clone_fn(THREAD_FLAGS,
				      g_thread_stack[1] + sizeof(g_thread_stack[1]),
				      spinner, 0);
		for (;;)
			(void)S0(SYS_sched_yield);
	}
	for (i = 0; i < 200 && (tids[0] <= 0 || tids[1] <= 0); i++)
		rt_sleep_ms(5);
	CHECK(tids[0] > 0 && tids[1] > 0);
	rt_sleep_ms(50);
	EXPECT(S2(SYS_kill, pid, SIGKILL), 0);
	EXPECT(conf_child_status(pid, &status, WAIT_MS), pid);
	CHECK(RT_SIGNALED(status) && RT_TERMSIG(status) == SIGKILL);
	rt_sleep_ms(50);
	for (i = 0; i < 2; i++)
	{
		path[0] = '\0';
		rt_cat(path, sizeof(path), "/proc/");
		rt_catn(path, sizeof(path), tids[i]);
		rt_cat(path, sizeof(path), "/stat");
		rt_diag("thread", i);
		/* Gone, or at most a zombie left for init to reap; never alive. */
		CHECK(proc_state(path) == 0 || proc_state(path) == 'Z');
	}
	return CONF_PASS;
}

/*
 * Small gaps of tests/tools/smp_entry_gate/ltp_gaps.tsv: one case per gap,
 * named after the gap id. Each one passes on Linux 7.3.
 */
#define PR_SET_TIMERSLACK_ 29
#define PR_GET_TIMERSLACK_ 30
#define PER_UNAME26_ 0x0020000
#define CASE_UID 1000
#define CASE_GID 100
#define CASE_GROUP 200
#define OTHER_GROUP 150

/* prctl-timerslack: PR_{SET,GET}_TIMERSLACK, procfs, fork inheritance. */
int ltp_prctl_timerslack(void)
{
	char buf[32];
	long base;
	long pid;
	int status = 0;

	OK(base, S2(SYS_prctl, PR_GET_TIMERSLACK_, 0));
	CHECK(base > 0);
	EXPECT(S2(SYS_prctl, PR_SET_TIMERSLACK_, 70000), 0);
	EXPECT(S2(SYS_prctl, PR_GET_TIMERSLACK_, 0), 70000);
	CHECK(read_text("/proc/self/timerslack_ns", buf, sizeof(buf)) > 0);
	EXPECT(rt_atol(buf), 70000);
	OK(pid, rt_fork());
	if (pid == 0)
	{
		/* Both the child's slack and its default are the parent's slack. */
		if (S2(SYS_prctl, PR_GET_TIMERSLACK_, 0) != 70000)
			rt_exit(1);
		if (S2(SYS_prctl, PR_SET_TIMERSLACK_, 0) != 0)
			rt_exit(2);
		rt_exit(S2(SYS_prctl, PR_GET_TIMERSLACK_, 0) == 70000 ? 0 : 3);
	}
	EXPECT(conf_child_status(pid, &status, WAIT_MS), pid);
	EXPECT(RT_EXITCODE(status), 0);
	EXPECT(S2(SYS_prctl, PR_SET_TIMERSLACK_, 0), 0);
	EXPECT(S2(SYS_prctl, PR_GET_TIMERSLACK_, 0), base);
	return CONF_PASS;
}

/* iov-validate: the iovec array is checked before any I/O. */
int ltp_iov_validate(void)
{
	char buf[16];
	struct iovec bad[2] = { { buf, (size_t)-1 }, { buf, 4 } };
	struct iovec one[1] = { { buf, 4 } };
	struct iovec tail[3] = { { buf, 4 }, { buf, 0 }, { 0, 0 } };
	long fd = conf_creat("f", "0123456789");
	long dir;

	CHECK(fd >= 0);
	EXPECT_ERR(S3(SYS_writev, fd, bad, 2), EINVAL);
	EXPECT_ERR(S3(SYS_readv, fd, bad, 2), EINVAL);
	EXPECT_ERR(S3(SYS_writev, fd, one, -1), EINVAL);
	EXPECT(S3(SYS_writev, fd, one, 0), 0);
	EXPECT(S3(SYS_readv, fd, one, 0), 0);
	EXPECT_ERR(S3(SYS_writev, 999, one, -1), EBADF);
	EXPECT(S3(SYS_lseek, fd, 0, SEEK_END), 10);
	EXPECT(S3(SYS_writev, fd, tail, 3), 4);
	OK(dir, S4(SYS_openat, AT_FDCWD, ".", O_RDONLY | O_DIRECTORY, 0));
	EXPECT_ERR(S3(SYS_readv, dir, one, 1), EISDIR);
	return CONF_PASS;
}

static char g_big[4 * 4096];

/* pipe-ioctl: pipe2(O_DIRECT) packets, F_SETPIPE_SZ, FIONREAD. */
int ltp_pipe_ioctl(void)
{
	int fds[2];
	int avail = -1;
	char buf[8];
	long sz;

	EXPECT(S2(SYS_pipe2, fds, O_DIRECT | O_NONBLOCK), 0);
	CHECK(S2(SYS_fcntl, fds[1], F_GETFL) & O_DIRECT);
	/* Four slots, four packets, whatever the default size. */
	EXPECT(S3(SYS_fcntl, fds[1], F_SETPIPE_SZ, 4 * 4096), 4 * 4096);
	EXPECT(S3(SYS_write, fds[1], "abc", 3), 3);
	EXPECT(S3(SYS_write, fds[1], "de", 2), 2);
	EXPECT(S3(SYS_ioctl, fds[0], FIONREAD, &avail), 0);
	EXPECT(avail, 5);
	/* A packet read returns one write; a short read drops its rest. */
	EXPECT(S3(SYS_read, fds[0], buf, sizeof(buf)), 3);
	EXPECT(S3(SYS_write, fds[1], "fgh", 3), 3);
	EXPECT(S3(SYS_read, fds[0], buf, 1), 1);
	EXPECT(buf[0], 'd');
	EXPECT(S3(SYS_read, fds[0], buf, sizeof(buf)), 3);
	EXPECT(buf[0], 'f');
	S1(SYS_close, fds[0]);
	S1(SYS_close, fds[1]);

	EXPECT(S2(SYS_pipe2, fds, O_NONBLOCK), 0);
	OK(sz, S2(SYS_fcntl, fds[1], F_GETPIPE_SZ));
	CHECK(sz >= 4096);
	EXPECT(S3(SYS_fcntl, fds[1], F_SETPIPE_SZ, 0), 4096);
	EXPECT(S2(SYS_fcntl, fds[0], F_GETPIPE_SZ), 4096);
	EXPECT(S3(SYS_fcntl, fds[1], F_SETPIPE_SZ, 3 * 4096), 4 * 4096);
	EXPECT(S3(SYS_write, fds[1], g_big, sizeof(g_big)), 4 * 4096);
	EXPECT_ERR(S3(SYS_write, fds[1], "x", 1), EAGAIN);
	EXPECT(S3(SYS_ioctl, fds[1], FIONREAD, &avail), 0);
	EXPECT(avail, 4 * 4096);
	EXPECT_ERR(S3(SYS_fcntl, fds[1], F_SETPIPE_SZ, 4096), EBUSY);
	return CONF_PASS;
}

/* select-semantics: the count is of set bits; a closed fd is EBADF. */
int ltp_select_semantics(void)
{
	struct timespec ts = { 0, 100000000L };
	fd_set r;
	fd_set w;
	long fd;

	EXPECT(S4(SYS_mknodat, AT_FDCWD, "fifo", S_IFIFO | 0600, 0), 0);
	OK(fd, S4(SYS_openat, AT_FDCWD, "fifo", O_RDWR, 0));
	EXPECT(S3(SYS_write, fd, "x", 1), 1);
	FD_ZERO(&r);
	FD_ZERO(&w);
	FD_SET(fd, &r);
	FD_SET(fd, &w);
	EXPECT(S6(SYS_pselect6, fd + 1, &r, &w, 0, &ts, 0), 2);
	CHECK(FD_ISSET(fd, &r) && FD_ISSET(fd, &w));
	FD_ZERO(&r);
	FD_SET(fd + 1, &r);
	EXPECT_ERR(S6(SYS_pselect6, fd + 2, &r, 0, 0, &ts, 0), EBADF);
	EXPECT_ERR(S6(SYS_pselect6, -1, 0, 0, 0, &ts, 0), EINVAL);
	return CONF_PASS;
}

/* creat-einval: a name may hold any byte but '/' and NUL (LTP's "\n"). */
int ltp_creat_name_bytes(void)
{
	static const char name[] = "a\nb|<>\\c";
	long fd;

	OK(fd, S4(SYS_openat, AT_FDCWD, name, O_CREAT | O_WRONLY | O_TRUNC,
		  0644));
	S1(SYS_close, fd);
	EXPECT(S3(SYS_unlinkat, AT_FDCWD, name, 0), 0);
	return CONF_PASS;
}

/* path-enotdir: a regular file as a path prefix; an empty image. */
int ltp_path_enotdir(void)
{
	char *argv[2] = { "x", 0 };
	char *envp[1] = { 0 };
	long fd = conf_creat("f", 0);

	CHECK(fd >= 0);
	S1(SYS_close, fd);
	EXPECT_ERR(S3(SYS_unlinkat, AT_FDCWD, "f/x", 0), ENOTDIR);
	EXPECT_ERR(S5(SYS_linkat, AT_FDCWD, "f/x", AT_FDCWD, "n", 0), ENOTDIR);
	EXPECT_ERR(S3(SYS_mkdirat, AT_FDCWD, "f/d", 0755), ENOTDIR);
	EXPECT_ERR(S3(SYS_execve, "f/x", argv, envp), ENOTDIR);
	fd = conf_creat("empty", 0);
	CHECK(fd >= 0);
	S1(SYS_close, fd);
	EXPECT(S3(SYS_fchmodat, AT_FDCWD, "empty", 0755), 0);
	EXPECT_ERR(S3(SYS_execve, "empty", argv, envp), ENOEXEC);
	/* getcwd03: chdir(2) through a relative symlink to a directory. */
	EXPECT(S3(SYS_mkdirat, AT_FDCWD, "d", 0755), 0);
	EXPECT(S3(SYS_symlinkat, "d", AT_FDCWD, "l"), 0);
	EXPECT(S1(SYS_chdir, "l"), 0);
	return CONF_PASS;
}

/* getcwd-erange: a buffer too short is ERANGE before any copy. */
int ltp_getcwd_erange(void)
{
	char buf[8];

	EXPECT_ERR(S2(SYS_getcwd, buf, 0), ERANGE);
	EXPECT_ERR(S2(SYS_getcwd, buf, 1), ERANGE);
	EXPECT_ERR(S2(SYS_getcwd, 0, 1), ERANGE);
	EXPECT_ERR(S2(SYS_getcwd, 0, 4096), EFAULT);
	return CONF_PASS;
}

static volatile long g_ids[3];
static unsigned char g_ids_stack[16384] __attribute__((aligned(16)));

static int ids_thread(void *arg)
{
	(void)arg;
	g_ids[0] = S0(SYS_getpid);
	g_ids[1] = S0(SYS_gettid);
	g_ids[2] = S0(SYS_getppid);
	return 0;
}

/* clone(2) with no new stack: returns twice like fork(2). */
static long clone_tids(unsigned long flags, volatile int *ptid,
		       volatile int *ctid)
{
#if defined(__aarch64__)
	return S5(SYS_clone, flags, 0, ptid, 0, ctid);
#else
	return S5(SYS_clone, flags, 0, ptid, ctid, 0);
#endif
}

/* In a thread: getpid() is the group's, gettid() its own, getppid() the group's parent. */
static int thread_ids_check(void)
{
	long me = S0(SYS_getpid);
	long tid;
	int i;

	tid = rt_clone_fn(THREAD_FLAGS, g_ids_stack + sizeof(g_ids_stack),
			  ids_thread, 0);
	if (tid <= 0)
		return 1;
	for (i = 0; i < 400 && !g_ids[2]; i++)
		rt_sleep_ms(5);
	if (g_ids[0] != me)
		return 2;
	if (g_ids[1] != tid)
		return 3;
	return g_ids[2] == S0(SYS_getppid) ? 0 : 4;
}

/* thread-ids: ids in a thread; CLONE_*_SETTID; CLONE_PARENT. */
int ltp_thread_ids(void)
{
	volatile int ptid = 0;
	volatile int ctid = 0;
	long me = S0(SYS_getpid);
	long pid;
	int status = 0;

	/* In its own process: the thread must not be our wait(2) child. */
	OK(pid, rt_fork());
	if (pid == 0)
		rt_exit(thread_ids_check());
	EXPECT(conf_child_status(pid, &status, WAIT_MS), pid);
	EXPECT(RT_EXITCODE(status), 0);

	OK(pid, clone_tids(CLONE_CHILD_SETTID | CLONE_PARENT_SETTID | SIGCHLD,
			   &ptid, &ctid));
	if (pid == 0)
		rt_exit(ctid == S0(SYS_getpid) ? 0 : 1);
	EXPECT(ptid, pid);
	EXPECT(conf_child_status(pid, &status, WAIT_MS), pid);
	EXPECT(RT_EXITCODE(status), 0);

	/* A CLONE_PARENT child of our child is our child. */
	OK(pid, rt_fork());
	if (pid == 0)
		rt_exit(clone_tids(CLONE_PARENT | SIGCHLD, 0, 0) == 0 ?
			(S0(SYS_getppid) == me ? 7 : 8) : 0);
	EXPECT(conf_child_status(pid, &status, WAIT_MS), pid);
	EXPECT(RT_EXITCODE(status), 0);
	CHECK(conf_child_status(-1, &status, WAIT_MS) > 0);
	EXPECT(RT_EXITCODE(status), 7);
	return CONF_PASS;
}

static char g_text[16384];

/*
 * procfs-sysctl: kernel.tainted, fs.pipe-max-size, the maps line format.
 */
int ltp_procfs_sysctl(void)
{
	char want[32];
	char *line;
	char *base;
	long n;

	CHECK(read_text("/proc/sys/kernel/pid_max", g_text, 64) > 0);
	CHECK(rt_atol(g_text) >= 301);
	CHECK(read_text("/proc/sys/kernel/tainted", g_text, 64) > 0);
	CHECK(g_text[0] >= '0' && g_text[0] <= '9');
	CHECK(read_text("/proc/sys/fs/pipe-max-size", g_text, 64) > 0);
	CHECK(rt_atol(g_text) >= 4096);

	/* mmap04: the second page of a PROT_NONE pair, remapped rw-p. */
	base = (char *)S6(SYS_mmap, 0, 8192, PROT_NONE,
			  MAP_SHARED | MAP_ANONYMOUS, -1, 0);
	CHECK((unsigned long)base < (unsigned long)-4095L);
	CHECK(S6(SYS_mmap, base + 4096, 4096, PROT_READ | PROT_WRITE,
		 MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED, -1, 0) == (long)(base + 4096));
	want[0] = '\n';
	want[1] = '\0';
	{
		static const char hex[] = "0123456789abcdef";
		unsigned long v = (unsigned long)(base + 4096);
		char digits[20];
		int k = 0;

		do
		{
			digits[k++] = hex[v & 15];
			v >>= 4;
		} while (v);
		while (k < 8)
			digits[k++] = '0';
		n = 1;
		while (k)
			want[n++] = digits[--k];
		want[n++] = '-';
		want[n] = '\0';
	}
	CHECK(read_text("/proc/self/maps", g_text + 1, sizeof(g_text) - 1) > 0);
	g_text[0] = '\n';
	line = 0;
	for (n = 0; g_text[n]; n++)
		if (rt_memeq(g_text + n, want, rt_strlen(want)))
		{
			line = g_text + n + rt_strlen(want);
			break;
		}
	CHECK(line != 0);
	while (*line && *line != ' ')
		line++;
	CHECK(rt_memeq(line, " rw-p ", 6));
	return CONF_PASS;
}

/* user-ptr-fault: gettimeofday(2) with a bad pointer is EFAULT. */
int ltp_user_ptr_fault(void)
{
	struct timeval tv;

	EXPECT_ERR(S2(SYS_gettimeofday, (void *)-1L, 0), EFAULT);
	EXPECT_ERR(S2(SYS_gettimeofday, &tv, (void *)-1L), EFAULT);
	return CONF_PASS;
}

/* sched-affinity: one-CPU sched_{get,set}affinity(2). */
int ltp_sched_affinity(void)
{
	unsigned long mask[16];
	unsigned long one = 1;
	unsigned long none = 0;
	long n;

	rt_fill(mask, 0, sizeof(mask));
	OK(n, S3(SYS_sched_getaffinity, 0, sizeof(mask), mask));
	CHECK(n >= 8 && n <= (long)sizeof(mask) && n % 8 == 0);
	CHECK(mask[0] & 1);
	EXPECT_ERR(S3(SYS_sched_getaffinity, 0, 4, mask), EINVAL);
	EXPECT_ERR(S3(SYS_sched_getaffinity, 0, 12, mask), EINVAL);
	EXPECT_ERR(S3(SYS_sched_getaffinity, 0x3ffffff0, sizeof(mask), mask), ESRCH);
	EXPECT(S3(SYS_sched_setaffinity, 0, sizeof(one), &one), 0);
	EXPECT_ERR(S3(SYS_sched_setaffinity, 0, sizeof(none), &none), EINVAL);
	OK(n, S3(SYS_sched_getaffinity, 0, sizeof(mask), mask));
	EXPECT(mask[0], 1);
	return CONF_PASS;
}

/* personality: any persona is stored; UNAME26 reports a 2.6 release. */
int ltp_personality(void)
{
	struct utsname u;
	long old;

	OK(old, S1(SYS_personality, 0xffffffffL));
	EXPECT(S1(SYS_personality, PER_UNAME26_), old);
	EXPECT(S1(SYS_personality, 0xffffffffL), PER_UNAME26_);
	EXPECT(S1(SYS_uname, &u), 0);
	CHECK(rt_memeq(u.release, "2.6.", 4));
	EXPECT(S1(SYS_personality, 0), PER_UNAME26_);
	EXPECT(S1(SYS_uname, &u), 0);
	CHECK(!rt_memeq(u.release, "2.6.", 4));
	return CONF_PASS;
}

static long stat_of(const char *path, struct stat *st, int flags)
{
	return S4(SYS_newfstatat, AT_FDCWD, path, st, flags);
}

/* mode-bits: O_CREAT keeps S_ISVTX; chown(2) drops S_ISUID and S_ISGID|S_IXGRP. */
int ltp_mode_bits(void)
{
	struct stat st;
	long fd;

	S1(SYS_umask, 0);
	OK(fd, S4(SYS_openat, AT_FDCWD, "s", O_CREAT | O_RDWR, 01777));
	EXPECT(S2(SYS_fstat, fd, &st), 0);
	EXPECT(st.st_mode & 07777, 01777);
	EXPECT(S3(SYS_fchmodat, AT_FDCWD, "s", 06770), 0);
	EXPECT(S5(SYS_fchownat, AT_FDCWD, "s", 0, 0, 0), 0);
	EXPECT(stat_of("s", &st, 0), 0);
	EXPECT(st.st_mode & 07777, 0770);
	EXPECT(S2(SYS_fchmod, fd, 06770), 0);
	EXPECT(S3(SYS_fchown, fd, 0, 0), 0);
	EXPECT(S2(SYS_fstat, fd, &st), 0);
	EXPECT(st.st_mode & 07777, 0770);
	/* S_ISGID without group execute is mandatory locking: kept. */
	EXPECT(S2(SYS_fchmod, fd, 02740), 0);
	EXPECT(S3(SYS_fchown, fd, 0, 0), 0);
	EXPECT(S2(SYS_fstat, fd, &st), 0);
	EXPECT(st.st_mode & 07777, 02740);
	return CONF_PASS;
}

/* Become CASE_UID/CASE_GID with @group (if nonzero) as the only extra group. */
static int become_user(unsigned int group)
{
	unsigned int groups[1] = { group };

	if (S2(SYS_setgroups, group ? 1 : 0, groups) != 0 ||
	    S3(SYS_setresgid, CASE_GID, CASE_GID, CASE_GID) != 0 ||
	    S3(SYS_setresuid, CASE_UID, CASE_UID, CASE_UID) != 0)
		return -1;
	return 0;
}

/* Run @fn in a child as CASE_UID; the child's exit code is the verdict. */
static int as_user(int (*fn)(void), unsigned int group)
{
	long pid = rt_fork();
	int status = 0;

	if (pid < 0)
		return 90;
	if (pid == 0)
		rt_exit(become_user(group) != 0 ? 91 : fn());
	if (conf_child_status(pid, &status, WAIT_MS) != pid || !RT_EXITED(status))
		return 92;
	return RT_EXITCODE(status);
}

static int chown_group_user(void)
{
	struct stat st;
	long fd = S4(SYS_openat, AT_FDCWD, "d/f", O_CREAT | O_RDWR, 0644);

	if (fd < 0)
		return 1;
	if (S5(SYS_fchownat, AT_FDCWD, "d/f", -1, CASE_GROUP, 0) != 0)
		return 2;
	if (stat_of("d/f", &st, 0) != 0 || st.st_gid != CASE_GROUP ||
	    st.st_uid != CASE_UID)
		return 3;
	if (S5(SYS_fchownat, AT_FDCWD, "d/f", -1, OTHER_GROUP, 0) != -EPERM)
		return 4;
	if (S3(SYS_fchown, fd, -1, CASE_GID) != 0)
		return 5;
	if (S3(SYS_fchown, fd, CASE_UID, -1) != 0)
		return 6;
	if (S3(SYS_fchown, fd, 0, -1) != -EPERM)
		return 7;
	return 0;
}

/* chown-group-perm: an owner may chown(-1, gid) to a group it is in. */
int ltp_chown_group_perm(void)
{
	S1(SYS_umask, 0);
	EXPECT(S3(SYS_mkdirat, AT_FDCWD, "d", 0777), 0);
	EXPECT(as_user(chown_group_user, CASE_GROUP), 0);
	return CONF_PASS;
}

/* o-path: an O_PATH descriptor and its dup do not read or write. */
int ltp_o_path(void)
{
	int avail;
	char c;
	long fd = conf_creat("f", "data");
	long dup;

	CHECK(fd >= 0);
	S1(SYS_close, fd);
	OK(fd, S4(SYS_openat, AT_FDCWD, "f", O_PATH, 0));
	EXPECT_ERR(S3(SYS_read, fd, &c, 1), EBADF);
	EXPECT_ERR(S3(SYS_write, fd, &c, 1), EBADF);
	EXPECT_ERR(S3(SYS_ioctl, fd, FIONREAD, &avail), EBADF);
	EXPECT_ERR(S6(SYS_mmap, 0, 4096, PROT_READ, MAP_PRIVATE, fd, 0), EBADF);
	OK(dup, S1(SYS_dup, fd));
	EXPECT_ERR(S3(SYS_read, dup, &c, 1), EBADF);
	CHECK(S2(SYS_fcntl, dup, F_GETFL) & O_PATH);
	return CONF_PASS;
}

/* execve-argc0: an empty argv reaches the new image as { "" } (argc 1). */
int ltp_execve_argc0(void)
{
	char *argv[1] = { 0 };
	char *envp[1] = { 0 };
	long pid;
	int status = 0;

	if (!conf_self)
		return CONF_TCONF;
	OK(pid, rt_fork());
	if (pid == 0)
	{
		S3(SYS_execve, conf_self, argv, envp);
		rt_exit(99);
	}
	EXPECT(conf_child_status(pid, &status, WAIT_MS), pid);
	EXPECT(RT_EXITCODE(status), CONF_ARGC0_PROBE_OK);
	return CONF_PASS;
}

/*
 * socketpair-proto: the socket is created (protocol checked) before the
 * family's socketpair op refuses it: AF_INET protocol mismatches are
 * EPROTONOSUPPORT, valid AF_INET sockets EOPNOTSUPP.
 */
int ltp_socketpair_proto(void)
{
	int sv[2];

	EXPECT_ERR(S4(SYS_socketpair, AF_INET, SOCK_DGRAM, 6, sv), EPROTONOSUPPORT);
	EXPECT_ERR(S4(SYS_socketpair, AF_INET, SOCK_STREAM, 1, sv), EPROTONOSUPPORT);
	EXPECT_ERR(S4(SYS_socketpair, AF_INET, SOCK_RAW, 0, sv), EPROTONOSUPPORT);
	EXPECT_ERR(S4(SYS_socketpair, AF_INET, SOCK_STREAM, 6, sv), EOPNOTSUPP);
	EXPECT_ERR(S4(SYS_socketpair, AF_INET, SOCK_DGRAM, 17, sv), EOPNOTSUPP);
	EXPECT_ERR(S4(SYS_socketpair, AF_UNIX, SOCK_STREAM, 6, sv), EPROTONOSUPPORT);
	EXPECT(S4(SYS_socketpair, AF_UNIX, SOCK_STREAM, AF_UNIX, sv), 0);
	return CONF_PASS;
}

/* waitpid-esrch: -INT_MIN is no process group. */
int ltp_waitpid_esrch(void)
{
	EXPECT_ERR(S4(SYS_wait4, (int)0x80000000u, 0, 0, 0), ESRCH);
	return CONF_PASS;
}

/* pwrite-append: on an O_APPEND file pwrite(2) appends (pwrite(2) BUGS). */
int ltp_pwrite_append(void)
{
	struct stat st;
	char buf[4];
	long fd;

	OK(fd, S4(SYS_openat, AT_FDCWD, "a", O_CREAT | O_RDWR | O_APPEND, 0644));
	EXPECT(S3(SYS_write, fd, "abcd", 4), 4);
	EXPECT(S4(SYS_pwrite64, fd, "xy", 2, 0), 2);
	EXPECT(S2(SYS_fstat, fd, &st), 0);
	EXPECT(st.st_size, 6);
	EXPECT(S4(SYS_pread64, fd, buf, 4, 0), 4);
	CHECK(rt_memeq(buf, "abcd", 4));
	return CONF_PASS;
}

/* lstat-symlink: lstat(2) (x86_64) and fstatat(AT_SYMLINK_NOFOLLOW). */
int ltp_lstat_symlink(void)
{
	struct stat st;

	EXPECT(S3(SYS_symlinkat, "target123", AT_FDCWD, "l"), 0);
#ifdef SYS_lstat
	EXPECT(S2(SYS_lstat, "l", &st), 0);
	CHECK(S_ISLNK(st.st_mode));
	EXPECT(st.st_size, 9);
	EXPECT(st.st_uid, S0(SYS_getuid));
	EXPECT(st.st_gid, S0(SYS_getgid));
#endif
	EXPECT(stat_of("l", &st, AT_SYMLINK_NOFOLLOW), 0);
	CHECK(S_ISLNK(st.st_mode));
	EXPECT(st.st_size, 9);
	return CONF_PASS;
}

static int setgid_dir_user(void)
{
	struct stat st;
	long fd;

	if (S3(SYS_mkdirat, AT_FDCWD, "g/sub", 0755) != 0)
		return 1;
	if (stat_of("g/sub", &st, 0) != 0 || st.st_gid != CASE_GROUP ||
	    !(st.st_mode & S_ISGID))
		return 2;
	/* Not in the directory's group: S_ISGID|S_IXGRP is dropped. */
	fd = S4(SYS_openat, AT_FDCWD, "g/f", O_CREAT | O_RDWR, 02755);
	if (fd < 0 || S2(SYS_fstat, fd, &st) != 0)
		return 3;
	if (st.st_gid != CASE_GROUP || (st.st_mode & 07777) != 0755)
		return 4;
	fd = S4(SYS_openat, AT_FDCWD, "plain/f", O_CREAT | O_RDWR, 0644);
	if (fd < 0 || S2(SYS_fstat, fd, &st) != 0 || st.st_gid != CASE_GID)
		return 5;
	return 0;
}

static int setgid_dir_member(void)
{
	struct stat st;
	long fd = S4(SYS_openat, AT_FDCWD, "g/m", O_CREAT | O_RDWR, 02755);

	if (fd < 0 || S2(SYS_fstat, fd, &st) != 0)
		return 1;
	return st.st_gid == CASE_GROUP && (st.st_mode & 07777) == 02755 ? 0 : 2;
}

/* setgid-dir: entries of a S_ISGID directory take its group (inode_init_owner). */
int ltp_setgid_dir(void)
{
	S1(SYS_umask, 0);
	EXPECT(S3(SYS_mkdirat, AT_FDCWD, "g", 0777), 0);
	EXPECT(S5(SYS_fchownat, AT_FDCWD, "g", 0, CASE_GROUP, 0), 0);
	EXPECT(S3(SYS_fchmodat, AT_FDCWD, "g", 02777), 0);
	EXPECT(S3(SYS_mkdirat, AT_FDCWD, "plain", 0777), 0);
	EXPECT(as_user(setgid_dir_user, 0), 0);
	EXPECT(as_user(setgid_dir_member, CASE_GROUP), 0);
	return CONF_PASS;
}

/* symlink-eloop: more than 40 links is ELOOP, not ENAMETOOLONG. */
int ltp_symlink_eloop(void)
{
	char path[128];
	struct stat st;
	char buf[8];
	int i;

	EXPECT(S3(SYS_mkdirat, AT_FDCWD, "e", 0755), 0);
	EXPECT(S3(SYS_symlinkat, "../e", AT_FDCWD, "e/e"), 0);
	path[0] = '\0';
	rt_cat(path, sizeof(path), "e");
	for (i = 0; i < 43; i++)
		rt_cat(path, sizeof(path), "/e");
	EXPECT_ERR(stat_of(path, &st, 0), ELOOP);
	EXPECT_ERR(S4(SYS_readlinkat, AT_FDCWD, path, buf, sizeof(buf)), ELOOP);
	EXPECT(S3(SYS_symlinkat, "b", AT_FDCWD, "a"), 0);
	EXPECT(S3(SYS_symlinkat, "a", AT_FDCWD, "b"), 0);
	EXPECT_ERR(stat_of("a", &st, 0), ELOOP);
	return CONF_PASS;
}

static int perm_user(void)
{
	if (S4(SYS_openat, AT_FDCWD, "n", O_RDONLY | O_NOATIME, 0) != -EPERM)
		return 1;
	if (S3(SYS_unlinkat, AT_FDCWD, "t/d", AT_REMOVEDIR) != -EPERM)
		return 2;
	if (S3(SYS_unlinkat, AT_FDCWD, "t/f", 0) != -EPERM)
		return 3;
	return 0;
}

/* perm-nonroot: O_NOATIME owner rule, sticky directory, truncate(2) checks. */
int ltp_perm_nonroot(void)
{
	struct { unsigned long cur, max; } lim = { 4096, 4096 };
	unsigned long xfsz = 1UL << (SIGXFSZ - 1);
	long fd;

	S1(SYS_umask, 0);
	fd = conf_creat("n", 0);
	CHECK(fd >= 0);
	EXPECT(S2(SYS_fchmod, fd, 0666), 0);
	EXPECT(S3(SYS_mkdirat, AT_FDCWD, "t", 01777), 0);
	EXPECT(S3(SYS_mkdirat, AT_FDCWD, "t/d", 0777), 0);
	fd = conf_creat("t/f", 0);
	CHECK(fd >= 0);
	EXPECT(S2(SYS_fchmod, fd, 0666), 0);
	EXPECT(as_user(perm_user, 0), 0);
	EXPECT_ERR(S2(SYS_truncate, "t", 0), EISDIR);
	EXPECT(S4(SYS_rt_sigprocmask, SIG_BLOCK, &xfsz, 0, 8), 0);
	EXPECT(S4(SYS_prlimit64, 0, RLIMIT_FSIZE, &lim, 0), 0);
	EXPECT_ERR(S2(SYS_truncate, "n", 8192), EFBIG);
	EXPECT(S2(SYS_truncate, "n", 4096), 0);
	return CONF_PASS;
}

/* setpgid-exec: a child that has exec'd is EACCES to setpgid(2). */
int ltp_setpgid_exec(void)
{
	char *argv[5] = { 0, "--probe", "sleep", "2000", 0 };
	char *envp[1] = { 0 };
	long pid;
	int status = 0;

	if (!conf_self)
		return CONF_TCONF;
	argv[0] = (char *)conf_self;
	OK(pid, rt_fork());
	if (pid == 0)
	{
		rt_sleep_ms(200);
		S3(SYS_execve, conf_self, argv, envp);
		rt_exit(99);
	}
	EXPECT(S2(SYS_setpgid, pid, pid), 0);
	rt_sleep_ms(600);
	EXPECT_ERR(S2(SYS_setpgid, pid, pid), EACCES);
	EXPECT(S2(SYS_kill, pid, SIGKILL), 0);
	EXPECT(conf_child_status(pid, &status, WAIT_MS), pid);
	return CONF_PASS;
}

/* perm-nonroot (truncate03): truncate(2) through a symlink loop is ELOOP. */
int ltp_truncate_symlink_loop(void)
{
	EXPECT(S3(SYS_symlinkat, "l2", AT_FDCWD, "l1"), 0);
	EXPECT(S3(SYS_symlinkat, "l1", AT_FDCWD, "l2"), 0);
	EXPECT_ERR(S2(SYS_truncate, "l1", 0), ELOOP);
	return CONF_PASS;
}

/* Stream bytes for pipe data checks: no short period, so a misplaced page shows. */
static unsigned long g_wseq;
static unsigned long g_rseq;
static unsigned char g_pipe_out[65536 + 4096];
static unsigned char g_pipe_in[65536 + 4096];

static unsigned char seq_byte(unsigned long i)
{
	return (unsigned char)(i * 7 + i / 251);
}

/* Write @n stream bytes; the write's result. */
static long pipe_put(int fd, long n)
{
	long i;
	long r;

	for (i = 0; i < n; i++)
		g_pipe_out[i] = seq_byte(g_wseq + (unsigned long)i);
	r = S3(SYS_write, fd, g_pipe_out, n);
	if (r > 0)
		g_wseq += (unsigned long)r;
	return r;
}

/* Read up to @n bytes; the count, or -1000 when they are not the stream's. */
static long pipe_get(int fd, long n)
{
	long r = S3(SYS_read, fd, g_pipe_in, n);
	long i;

	for (i = 0; i < r; i++)
		if (g_pipe_in[i] != seq_byte(g_rseq + (unsigned long)i))
			return -1000;
	if (r > 0)
		g_rseq += (unsigned long)r;
	return r;
}

/*
 * pipe-default-size (pipe12): a new pipe holds 64 KiB; a write of at most
 * PIPE_BUF is atomic, a larger one into a non-empty pipe may be short;
 * F_SETPIPE_SZ keeps the queued bytes in order when it grows a wrapped
 * ring and when it shrinks onto one.
 */
int ltp_pipe_default_size(void)
{
	int fds[2];
	int avail = -1;
	long n;

	EXPECT(S2(SYS_pipe2, fds, O_NONBLOCK), 0);
	EXPECT(S2(SYS_fcntl, fds[1], F_GETPIPE_SZ), 65536);
	EXPECT(pipe_put(fds[1], 1), 1);
	OK(n, pipe_put(fds[1], 65536 + 4096));
	CHECK(n > 0 && n < 65536);
	EXPECT(pipe_get(fds[0], 65536 + 4096), n + 1);
	EXPECT(pipe_put(fds[1], 65536 + 4096), 65536);
	EXPECT_ERR(S3(SYS_write, fds[1], "x", 1), EAGAIN);
	EXPECT(S3(SYS_ioctl, fds[0], FIONREAD, &avail), 0);
	EXPECT(avail, 65536);
	EXPECT(pipe_get(fds[0], 65536), 65536);
	/* 100 bytes free: 200 is atomic and does not fit, 50 does. */
	EXPECT(pipe_put(fds[1], 65536 - 100), 65536 - 100);
	EXPECT_ERR(S3(SYS_write, fds[1], g_pipe_out, 200), EAGAIN);
	EXPECT(pipe_put(fds[1], 50), 50);
	EXPECT_ERR(S3(SYS_fcntl, fds[1], F_SETPIPE_SZ, 8192), EBUSY);
	EXPECT(S3(SYS_fcntl, fds[1], F_SETPIPE_SZ, 65537), 131072);
	EXPECT(pipe_get(fds[0], 65536), 65536 - 50);
	S1(SYS_close, fds[0]);
	S1(SYS_close, fds[1]);

	/* Growing a full ring read from mid-page keeps the byte order. */
	EXPECT(S2(SYS_pipe2, fds, O_NONBLOCK), 0);
	g_wseq = g_rseq = 0;
	EXPECT(S3(SYS_fcntl, fds[1], F_SETPIPE_SZ, 16384), 16384);
	EXPECT(pipe_put(fds[1], 16384), 16384);
	EXPECT(pipe_get(fds[0], 100), 100);
	EXPECT(S3(SYS_fcntl, fds[1], F_SETPIPE_SZ, 32768), 32768);
	EXPECT(pipe_put(fds[1], 100), 100);
	EXPECT(pipe_get(fds[0], 65536), 16384);
	EXPECT(pipe_put(fds[1], 300), 300);
	EXPECT(pipe_get(fds[0], 65536), 300);
	S1(SYS_close, fds[0]);
	S1(SYS_close, fds[1]);
	return CONF_PASS;
}

static long write_text(const char *path, const char *text)
{
	long fd = S4(SYS_openat, AT_FDCWD, path, O_WRONLY, 0);
	long n;

	if (fd < 0)
		return fd;
	n = S3(SYS_write, fd, text, rt_strlen(text));
	S1(SYS_close, fd);
	return n;
}

#define PIPE_SOFT "/proc/sys/fs/pipe-user-pages-soft"
#define PIPE_HARD "/proc/sys/fs/pipe-user-pages-hard"

/* As CASE_UID with soft 32 and hard 34 pages: 16 + 16 + 2, then none. */
static int pipe_user_pages_child(void)
{
	int a[2], b[2], c[2], d[2];

	EXPECT(S2(SYS_pipe2, a, 0), 0);
	EXPECT(S2(SYS_fcntl, a[1], F_GETPIPE_SZ), 65536);
	/* Above pipe-max-size needs privilege. */
	EXPECT_ERR(S3(SYS_fcntl, a[1], F_SETPIPE_SZ, 2 * 1048576), EPERM);
	EXPECT(S2(SYS_pipe2, b, 0), 0);
	EXPECT(S2(SYS_fcntl, b[1], F_GETPIPE_SZ), 65536);
	EXPECT(S2(SYS_pipe2, c, 0), 0);
	EXPECT(S2(SYS_fcntl, c[1], F_GETPIPE_SZ), 8192);
	EXPECT_ERR(S2(SYS_pipe2, d, 0), ENFILE);
	S1(SYS_close, c[0]);
	S1(SYS_close, c[1]);
	EXPECT(S2(SYS_pipe2, c, 0), 0);
	EXPECT(S2(SYS_fcntl, c[1], F_GETPIPE_SZ), 8192);
	/* Shrinking frees pages; growing past the soft limit is EPERM. */
	EXPECT(S3(SYS_fcntl, a[1], F_SETPIPE_SZ, 4096), 4096);
	EXPECT_ERR(S3(SYS_fcntl, c[1], F_SETPIPE_SZ, 65536), EPERM);
	EXPECT(S3(SYS_fcntl, c[1], F_SETPIPE_SZ, 16384), 16384);
	return 0;
}

/* pipe-user-pages (pipe15): per-user pipe pages, Linux soft/hard limits. */
int ltp_pipe_user_pages(void)
{
	int fds[2];
	int r;

	CHECK(read_text("/proc/sys/fs/pipe-max-size", g_text, 64) > 0);
	CHECK(rt_streq(g_text, "1048576\n"));
	CHECK(read_text(PIPE_SOFT, g_text, 64) > 0);
	CHECK(rt_streq(g_text, "16384\n"));
	CHECK(read_text(PIPE_HARD, g_text, 64) > 0);
	CHECK(rt_streq(g_text, "0\n"));
	EXPECT(write_text(PIPE_SOFT, "32\n"), 3);
	EXPECT(write_text(PIPE_HARD, "34\n"), 3);
	r = as_user(pipe_user_pages_child, 0);
	/* Root is exempt. */
	EXPECT(S2(SYS_pipe2, fds, 0), 0);
	EXPECT(S2(SYS_fcntl, fds[1], F_GETPIPE_SZ), 65536);
	S1(SYS_close, fds[0]);
	S1(SYS_close, fds[1]);
	EXPECT(write_text(PIPE_SOFT, "16384\n"), 6);
	EXPECT(write_text(PIPE_HARD, "0\n"), 2);
	EXPECT(r, 0);
	return CONF_PASS;
}

/* eventfd-poll (eventfd04): a counter at its maximum is not writable. */
int ltp_eventfd_full_poll(void)
{
	struct timespec zero = { 0, 0 };
	struct pollfd pfd;
	fd_set wr;
	uint64_t v = 0xfffffffffffffffeULL;
	long fd;

	OK(fd, S2(SYS_eventfd2, 0, O_NONBLOCK));
	pfd.fd = (int)fd;
	pfd.events = POLLOUT;
	pfd.revents = 0;
	EXPECT(S5(SYS_ppoll, &pfd, 1, &zero, 0, 8), 1);
	EXPECT(S3(SYS_write, fd, &v, sizeof(v)), 8);
	pfd.revents = 0;
	EXPECT(S5(SYS_ppoll, &pfd, 1, &zero, 0, 8), 0);
	FD_ZERO(&wr);
	FD_SET((int)fd, &wr);
	EXPECT(S6(SYS_pselect6, fd + 1, 0, &wr, 0, &zero, 0), 0);
	v = 1;
	EXPECT_ERR(S3(SYS_write, fd, &v, sizeof(v)), EAGAIN);
	EXPECT(S3(SYS_read, fd, &v, sizeof(v)), 8);
	CHECK(v == 0xfffffffffffffffeULL);
	EXPECT(S5(SYS_ppoll, &pfd, 1, &zero, 0, 8), 1);
	S1(SYS_close, fd);
	return CONF_PASS;
}

/* Linux CPU-time clockid: (~pid << 3) | per-thread 4 | PROF 0, VIRT 1, SCHED 2. */
#define CPUCLOCK_ID(pid, which) ((int)((~(unsigned int)(pid)) << 3) | (which))

static long cpu_ns(int clock)
{
	struct timespec ts;
	long r = S2(SYS_clock_gettime, clock, &ts);

	return r < 0 ? r : ts.tv_sec * 1000000000L + ts.tv_nsec;
}

/*
 * thread-cpuclock (nice05): the clocks of pthread_getcpuclockid(3) and
 * clock_getcpuclockid(3) read; a thread clock is only for the own group.
 */
int ltp_cpu_clocks(void)
{
	struct timespec ts;
	long tid, pid, child, t0, t1, end;
	int p[2];
	int status = 0;
	char c;

	OK(tid, S0(SYS_gettid));
	OK(pid, S0(SYS_getpid));
	OK(t0, cpu_ns(CPUCLOCK_ID(tid, 6)));
	OK(t1, cpu_ns(CPUCLOCK_ID(0, 6)));
	OK(t1, cpu_ns(CPUCLOCK_ID(pid, 2)));
	OK(t1, cpu_ns(CPUCLOCK_ID(0, 1)));
	OK(t1, cpu_ns(CPUCLOCK_ID(pid, 0)));
	EXPECT(S2(SYS_clock_getres, CPUCLOCK_ID(pid, 2), &ts), 0);
	EXPECT_ERR(S2(SYS_clock_gettime, CPUCLOCK_ID(pid, 3), &ts), EINVAL);
	/* The thread clock advances while this thread runs. */
	end = rt_now_ms() + 2000;
	do
		t1 = cpu_ns(CPUCLOCK_ID(tid, 6));
	while (t1 == t0 && rt_now_ms() < end);
	CHECK(t1 > t0);

	EXPECT(S2(SYS_pipe2, p, 0), 0);
	OK(child, rt_fork());
	if (child == 0)
	{
		S1(SYS_close, p[1]);
		S3(SYS_read, p[0], &c, 1);
		rt_exit(0);
	}
	S1(SYS_close, p[0]);
	EXPECT(S2(SYS_clock_gettime, CPUCLOCK_ID(child, 2), &ts), 0);
	EXPECT_ERR(S2(SYS_clock_gettime, CPUCLOCK_ID(child, 6), &ts), EINVAL);
	S1(SYS_close, p[1]);
	EXPECT(conf_child_status(child, &status, WAIT_MS), child);
	EXPECT_ERR(S2(SYS_clock_gettime, CPUCLOCK_ID(child, 2), &ts), EINVAL);
	return CONF_PASS;
}

#define PID_MAX "/proc/sys/kernel/pid_max"

/* A child that sleeps until @p reaches EOF; @setid 1 setpgid, 2 setsid. */
static long pid_holder(const int *p, int setid)
{
	long pid = rt_fork();
	char c;

	if (pid != 0)
		return pid;
	S1(SYS_close, p[1]);
	if (setid == 1)
		S2(SYS_setpgid, 0, 0);
	if (setid == 2)
		S0(SYS_setsid);
	if (setid && rt_fork() != 0)
		rt_exit(0);
	S3(SYS_read, p[0], &c, 1);
	rt_exit(0);
}

/*
 * pid-reuse (fork13, wait402): pids wrap at a writable pid_max (32768 at
 * boot, root only, 301..4194304) to RESERVED_PIDS, skipping the pids still
 * held by a task, a process group or a session; wait4(pid_max + 1) is
 * ECHILD.
 */
int ltp_pid_max_wrap(void)
{
	long held[3] = { 0, 0, 0 };
	long pid, prev = 0;
	int p[2], status, i, j, wraps = 0;

	CHECK(read_text(PID_MAX, g_text, 64) > 0);
	CHECK(rt_streq(g_text, "32768\n"));
	EXPECT_ERR(S4(SYS_wait4, 32769, 0, 0, 0), ECHILD);
	EXPECT_ERR(write_text(PID_MAX, "300"), EINVAL);
	EXPECT_ERR(write_text(PID_MAX, "4194305"), EINVAL);
	EXPECT(write_text(PID_MAX, "4194304\n"), 8);
	CHECK(read_text(PID_MAX, g_text, 64) > 0);
	CHECK(rt_streq(g_text, "4194304\n"));
	EXPECT(write_text(PID_MAX, "400"), 3);
	EXPECT(S2(SYS_pipe2, p, 0), 0);
	/* Holders made after the first wrap sit in 300..399: a task, a
	 * process group and a session whose leaders are gone. */
	for (i = 0; i < 1200 && wraps < 3; i++)
	{
		for (j = 0; wraps == 1 && j < 3 && !held[2]; j++)
		{
			OK(held[j], pid_holder(p, j));
			if (j)
				EXPECT(conf_child_status(held[j], &status, WAIT_MS),
				       held[j]);
		}
		OK(pid, rt_fork());
		if (pid == 0)
			rt_exit(0);
		EXPECT(conf_child_status(pid, &status, WAIT_MS), pid);
		if (pid < prev)
			wraps++;
		prev = pid;
		CHECK(pid < 400 && (wraps == 0 || pid >= 300));
		CHECK(pid != held[0] && pid != held[1] && pid != held[2]);
	}
	S1(SYS_close, p[1]);
	S1(SYS_close, p[0]);
	EXPECT(write_text(PID_MAX, "32768"), 5);
	CHECK(wraps == 3);
	EXPECT(conf_child_status(held[0], &status, WAIT_MS), held[0]);
	return CONF_PASS;
}

#define PR_SET_CHILD_SUBREAPER_ 36
#define PR_GET_CHILD_SUBREAPER_ 37

/* The middle child of ltp_child_subreaper: two orphans, one a zombie. */
static int subreaper_middle(const int *p, long self)
{
	static char path[32];
	long zombie, end;
	int v = -1;
	char c;

	if (S2(SYS_prctl, PR_GET_CHILD_SUBREAPER_, &v) != 0 || v != 0)
		return 3;
	if (rt_fork() == 0)
	{
		S1(SYS_close, p[1]);
		S3(SYS_read, p[0], &c, 1);
		rt_exit(S0(SYS_getppid) == self ? 7 : 8);
	}
	zombie = rt_fork();
	if (zombie == 0)
		rt_exit(9);
	path[0] = '\0';
	rt_cat(path, sizeof(path), "/proc/");
	rt_catn(path, sizeof(path), zombie);
	rt_cat(path, sizeof(path), "/stat");
	end = rt_now_ms() + WAIT_MS;
	while (proc_state(path) != 'Z' && rt_now_ms() < end)
		rt_sleep_ms(2);
	return proc_state(path) == 'Z' ? 0 : 4;
}

/* wait4(-1) for up to WAIT_MS: the pid, -ECHILD or -ETIMEDOUT. */
static long wait_any(int *status)
{
	long end = rt_now_ms() + WAIT_MS;
	long r;

	while ((r = rt_wait(-1, status, WNOHANG)) == 0 && rt_now_ms() < end)
		rt_sleep_ms(2);
	return r == 0 ? -ETIMEDOUT : r;
}

/*
 * prctl-caps (prctl03): PR_SET_CHILD_SUBREAPER makes the caller adopt the
 * orphans of its descendants, a zombie one too; the flag is not inherited.
 */
int ltp_child_subreaper(void)
{
	long self, mid;
	int p[2], status, v = -1;

	OK(self, S0(SYS_getpid));
	EXPECT(S2(SYS_prctl, PR_GET_CHILD_SUBREAPER_, &v), 0);
	EXPECT(v, 0);
	EXPECT(S2(SYS_prctl, PR_SET_CHILD_SUBREAPER_, 2), 0);
	EXPECT(S2(SYS_prctl, PR_GET_CHILD_SUBREAPER_, &v), 0);
	EXPECT(v, 1);
	EXPECT(S2(SYS_pipe2, p, 0), 0);
	OK(mid, rt_fork());
	if (mid == 0)
		rt_exit(subreaper_middle(p, self));
	S1(SYS_close, p[0]);
	EXPECT(conf_child_status(mid, &status, WAIT_MS), mid);
	EXPECT(status, 0);
	CHECK(wait_any(&status) > 0 && RT_EXITCODE(status) == 9);
	S1(SYS_close, p[1]);
	CHECK(wait_any(&status) > 0 && RT_EXITCODE(status) == 7);
	EXPECT(wait_any(&status), -ECHILD);
	EXPECT(S2(SYS_prctl, PR_SET_CHILD_SUBREAPER_, 0), 0);
	return CONF_PASS;
}

#define CAP_V3 0x20080522
#define CAP_ALL 0x1ffffffffffUL
#define CAP_NET_BIND_ 10
#define CAP_NET_RAW_ 13
#define CAP_SYS_ADMIN_ 21
#define PR_SET_KEEPCAPS_ 8

/* capget(2) of @pid into @e, @p, @i; the syscall result. */
static long cap_get(long pid, unsigned long *e, unsigned long *p,
		    unsigned long *i)
{
	unsigned int hdr[2] = { CAP_V3, (unsigned int)pid };
	unsigned int d[6];
	long r = S2(SYS_capget, hdr, d);

	*e = d[0] | (unsigned long)d[3] << 32;
	*p = d[1] | (unsigned long)d[4] << 32;
	*i = d[2] | (unsigned long)d[5] << 32;
	return r;
}

static long cap_set(unsigned long e, unsigned long p, unsigned long i)
{
	unsigned int hdr[2] = { CAP_V3, 0 };
	unsigned int d[6] = { (unsigned int)e, (unsigned int)p, (unsigned int)i,
			      (unsigned int)(e >> 32), (unsigned int)(p >> 32),
			      (unsigned int)(i >> 32) };

	return S2(SYS_capset, hdr, d);
}

/* The "caps" probe exit code of conformance.c after an execve. */
static int exec_caps_probe(void)
{
	char *argv[5] = { 0, "--probe", "caps", "10", 0 };
	char *envp[1] = { 0 };

	argv[0] = (char *)conf_self;
	S3(SYS_execve, conf_self, argv, envp);
	return 99;
}

/*
 * Leave uid 0 step by step (with @keep PR_SET_KEEPCAPS), then exec as a
 * user; the exit code is the verdict.
 */
static int cap_setuid_child(int keep)
{
	unsigned long e, p, i;

	if (S2(SYS_prctl, PR_SET_KEEPCAPS_, keep) != 0)
		return 1;
	/* euid 0 -> user clears the effective set only. */
	if (S3(SYS_setresuid, CASE_UID, CASE_UID, 0) != 0 ||
	    cap_get(0, &e, &p, &i) != 0 || e != 0 || p != CAP_ALL)
		return 2;
	/* user -> euid 0 makes it the permitted set again. */
	if (S3(SYS_setresuid, -1, 0, -1) != 0 ||
	    cap_get(0, &e, &p, &i) != 0 || e != CAP_ALL)
		return 3;
	/* No uid 0 left: the sets go, but the permitted one with KEEPCAPS. */
	if (S3(SYS_setresuid, CASE_UID, CASE_UID, CASE_UID) != 0 ||
	    cap_get(0, &e, &p, &i) != 0 || e != 0 ||
	    p != (keep ? CAP_ALL : 0))
		return 4;
	return exec_caps_probe();
}

/*
 * prctl-caps (prctl02 and the LTP capability library): capget(2) and
 * capset(2) with the Linux sets; root holds every capability, dropping
 * uid 0 clears them (but PR_SET_KEEPCAPS), execve recomputes them, and
 * /proc/<pid>/status shows them.
 */
int ltp_capget_capset(void)
{
	unsigned int hdr[2] = { 0x12345678, 0 };
	unsigned long e, p, i;
	long pid;
	int status;

	EXPECT(cap_get(0, &e, &p, &i), 0);
	CHECK(e == CAP_ALL && p == CAP_ALL && i == 0);
	EXPECT(S2(SYS_capget, hdr, 0), 0);
	EXPECT(hdr[0], CAP_V3);
	hdr[0] = 1;
	EXPECT_ERR(S2(SYS_capget, hdr, &e), EINVAL);
	EXPECT_ERR(cap_get(-1, &e, &p, &i), EINVAL);
	EXPECT_ERR(cap_get(0x7ffffff0, &e, &p, &i), ESRCH);
	EXPECT(cap_get(S0(SYS_getppid), &e, &p, &i), 0);
	CHECK(e == CAP_ALL);

	/* Root's execve: every capability. */
	OK(pid, rt_fork());
	if (pid == 0)
		rt_exit(exec_caps_probe());
	EXPECT(conf_child_status(pid, &status, WAIT_MS), pid);
	EXPECT(RT_EXITCODE(status), 31);
	OK(pid, rt_fork());
	if (pid == 0)
		rt_exit(cap_setuid_child(0));
	EXPECT(conf_child_status(pid, &status, WAIT_MS), pid);
	/* A user's execve: nothing (probe bit 2, effective == permitted). */
	EXPECT(RT_EXITCODE(status), 4);
	OK(pid, rt_fork());
	if (pid == 0)
		rt_exit(cap_setuid_child(1));
	EXPECT(conf_child_status(pid, &status, WAIT_MS), pid);
	EXPECT(RT_EXITCODE(status), 4);

	/* LTP's TST_CAP_DROP: clear one effective bit. */
	EXPECT(cap_set(CAP_ALL & ~(1UL << CAP_SYS_ADMIN_), CAP_ALL, 0), 0);
	CHECK(read_text("/proc/self/status", g_text, sizeof(g_text)) > 0);
	CHECK(has_text(g_text, "CapEff:\t000001ffffdfffff\n"));
	CHECK(has_text(g_text, "CapBnd:\t000001ffffffffff\n"));
	EXPECT_ERR(cap_set(CAP_ALL, CAP_ALL & ~1UL, 0), EPERM);
	EXPECT(cap_set(0, CAP_ALL & ~(1UL << CAP_NET_RAW_), 0), 0);
	EXPECT_ERR(cap_set(0, CAP_ALL, 0), EPERM);
	EXPECT(cap_set(0, CAP_ALL & ~(1UL << CAP_NET_RAW_), 1UL << CAP_NET_BIND_), 0);
	EXPECT(cap_get(0, &e, &p, &i), 0);
	CHECK(e == 0 && i == 1UL << CAP_NET_BIND_);
	/* Without CAP_SETPCAP no inheritable bit outside the permitted set. */
	EXPECT_ERR(cap_set(0, CAP_ALL & ~(1UL << CAP_NET_RAW_), 1UL << CAP_NET_RAW_), EPERM);
	hdr[0] = CAP_V3;
	hdr[1] = (unsigned int)S0(SYS_getppid);
	EXPECT_ERR(S2(SYS_capset, hdr, &e), EPERM);
	return CONF_PASS;
}

#define PR_CAPBSET_READ_ 23
#define PR_CAPBSET_DROP_ 24
#define PR_GET_SECUREBITS_ 27
#define PR_SET_SECUREBITS_ 28
#define PR_CAP_AMBIENT_ 47
#define AMB_IS_SET 1
#define AMB_RAISE 2
#define AMB_LOWER 3
#define AMB_CLEAR_ALL 4
#define SECBIT_NO_CAP_AMBIENT_RAISE_ 0x40
#define CAP_SETUID_ 7
#define CAP_SETPCAP_ 8
#define CAPS3 (1UL << CAP_NET_RAW_ | 1UL << CAP_NET_BIND_ | 1UL << CAP_SETPCAP_)

static long ambient(long op, long cap)
{
	return S5(SYS_prctl, PR_CAP_AMBIENT_, op, cap, 0, 0);
}

/* A user with an ambient CAP_NET_BIND_SERVICE execs; the probe's code. */
static int ambient_exec_child(void)
{
	/* setresuid(2) asks for CAP_SETUID; uid 0 without it is refused. */
	if (S2(SYS_prctl, PR_SET_KEEPCAPS_, 1) != 0 ||
	    S3(SYS_setresuid, CASE_UID, CASE_UID, CASE_UID) != 0 ||
	    cap_set(CAPS3, CAPS3, CAPS3) != 0 ||
	    ambient(AMB_RAISE, CAP_NET_BIND_) != 0)
		return 1;
	return exec_caps_probe();
}

/*
 * prctl-caps (prctl02, prctl07): PR_CAPBSET_READ/DROP, PR_GET/SET_SECUREBITS
 * and PR_CAP_AMBIENT with the Linux permission rules; an ambient
 * capability survives a user's execve.
 */
int ltp_prctl_caps(void)
{
	long pid;
	int status;

	EXPECT(S2(SYS_prctl, PR_CAPBSET_READ_, CAP_SETPCAP_), 1);
	EXPECT_ERR(S2(SYS_prctl, PR_CAPBSET_READ_, 41), EINVAL);
	EXPECT(S1(SYS_prctl, PR_GET_SECUREBITS_), 0);
	EXPECT(ambient(AMB_CLEAR_ALL, 0), 0);
	EXPECT_ERR(ambient(AMB_CLEAR_ALL, 1), EINVAL);
	EXPECT_ERR(ambient(AMB_IS_SET, -1), EINVAL);
	EXPECT_ERR(ambient(-1, 0), EINVAL);

	/*
	 * Keep CAP_SETUID: setresuid(2) to a new uid needs it, and uid 0
	 * without that capability is EPERM (setresuid(2), Linux
	 * kernel/sys.c __sys_setresuid). A dropped capability cannot be
	 * raised again.
	 */
	EXPECT(cap_set(CAPS3 | (1UL << CAP_SETUID_),
		       CAPS3 | (1UL << CAP_SETUID_), CAPS3), 0);
	EXPECT(S2(SYS_prctl, PR_SET_SECUREBITS_, SECBIT_NO_CAP_AMBIENT_RAISE_), 0);
	EXPECT_ERR(ambient(AMB_RAISE, CAP_NET_BIND_), EPERM);
	EXPECT(S2(SYS_prctl, PR_SET_SECUREBITS_, 0), 0);
	EXPECT(ambient(AMB_RAISE, CAP_NET_BIND_), 0);
	EXPECT(ambient(AMB_RAISE, CAP_NET_BIND_), 0);
	EXPECT(ambient(AMB_IS_SET, CAP_NET_BIND_), 1);
	EXPECT(ambient(AMB_IS_SET, CAP_NET_RAW_), 0);
	CHECK(read_text("/proc/self/status", g_text, sizeof(g_text)) > 0);
	CHECK(has_text(g_text, "CapAmb:\t0000000000000400\n"));
	EXPECT(ambient(AMB_LOWER, CAP_NET_RAW_), 0);
	EXPECT(ambient(AMB_LOWER, CAP_NET_BIND_), 0);
	EXPECT(ambient(AMB_IS_SET, CAP_NET_BIND_), 0);

	OK(pid, rt_fork());
	if (pid == 0)
		rt_exit(ambient_exec_child());
	EXPECT(conf_child_status(pid, &status, WAIT_MS), pid);
	/* Probe: effective == permitted == { CAP_NET_BIND_SERVICE }. */
	EXPECT(RT_EXITCODE(status), 15);
	EXPECT(cap_set(CAPS3, CAPS3, CAPS3), 0);

	/* Leaving the inheritable set drops the ambient bit. */
	EXPECT(ambient(AMB_RAISE, CAP_NET_BIND_), 0);
	EXPECT(cap_set(CAPS3, CAPS3, CAPS3 & ~(1UL << CAP_NET_BIND_)), 0);
	EXPECT(ambient(AMB_IS_SET, CAP_NET_BIND_), 0);
	EXPECT_ERR(ambient(AMB_RAISE, CAP_NET_BIND_), EPERM);

	EXPECT(S2(SYS_prctl, PR_CAPBSET_DROP_, CAP_NET_RAW_), 0);
	EXPECT(S2(SYS_prctl, PR_CAPBSET_READ_, CAP_NET_RAW_), 0);
	/* Without CAP_SETPCAP (prctl02). */
	EXPECT(cap_set(0, CAPS3, 0), 0);
	EXPECT_ERR(S2(SYS_prctl, PR_CAPBSET_DROP_, 1), EPERM);
	EXPECT_ERR(S2(SYS_prctl, PR_SET_SECUREBITS_, 0), EPERM);
	/* Permitted without inheritable: no ambient raise (prctl07). */
	EXPECT_ERR(ambient(AMB_RAISE, CAP_NET_RAW_), EPERM);
	return CONF_PASS;
}

static volatile int g_chld;

static void on_chld(int sig)
{
	(void)sig;
	g_chld++;
}

/*
 * sigchld-wait (prctl03): reaping a child does not discard its SIGCHLD;
 * the handler runs whether the exit woke a blocked wait4 or came before.
 */
int ltp_sigchld_after_wait(void)
{
	long pid;
	int status;

	EXPECT(rt_sigaction(SIGCHLD, on_chld, SA_RESTART, 0), 0);
	g_chld = 0;
	OK(pid, rt_fork());
	if (pid == 0)
	{
		rt_sleep_ms(50);
		rt_exit(0);
	}
	EXPECT(rt_wait(pid, &status, 0), pid);
	CHECK(g_chld == 1);
	OK(pid, rt_fork());
	if (pid == 0)
		rt_exit(0);
	rt_sleep_ms(50);
	EXPECT(rt_wait(pid, &status, 0), pid);
	CHECK(g_chld == 2);
	EXPECT(rt_sigaction(SIGCHLD, SIG_DFL, 0, 0), 0);
	return CONF_PASS;
}

#define SIGQ_RT 40
#define SIGQ_SI_QUEUE (-1)

struct sigq_info
{
	int signo;
	int err;
	int code;
	int pad;
	int pid;
	unsigned int uid;
	long value;
	char rest[128 - 32];
};

/* rt_sigqueueinfo(2) of @sig to the caller with an SI_QUEUE siginfo. */
static long sigq_self(int sig)
{
	struct sigq_info si;

	rt_fill(&si, 0, sizeof(si));
	si.signo = sig;
	si.code = SIGQ_SI_QUEUE;
	si.pid = (int)S0(SYS_getpid);
	si.uid = (unsigned int)S0(SYS_getuid);
	return S3(SYS_rt_sigqueueinfo, si.pid, sig, &si);
}

/* Soft RLIMIT_SIGPENDING of the caller; the hard limit stays infinite. */
static long sigq_limit(unsigned long n)
{
	unsigned long lim[2] = { n, ~0UL };

	return S4(SYS_prlimit64, 0, RLIMIT_SIGPENDING, lim, 0);
}

/*
 * As CASE_UID, which has nothing queued: a signal queued by this process
 * counts against the RLIMIT_SIGPENDING of another process of the same user,
 * and delivering it gives the slot back.
 */
static volatile int g_sigq_hits;

static void on_sigq(int sig)
{
	(void)sig;
	g_sigq_hits++;
}

static int sigpending_user(void)
{
	unsigned long rt = SIGBIT(SIGQ_RT);
	int status = 0;
	long pid;

	if (sigq_limit(~0UL) != 0 ||
	    rt_sigaction(SIGQ_RT, on_sigq, 0, 0) != 0 ||
	    S4(SYS_rt_sigprocmask, SIG_BLOCK, &rt, 0, 8) != 0)
		return 1;
	if (sigq_self(SIGQ_RT) != 0)
		return 2;
	pid = rt_fork();
	if (pid == 0)
		rt_exit(sigq_limit(1) == 0 && sigq_self(SIGQ_RT) == -EAGAIN ?
			0 : 1);
	if (conf_child_status(pid, &status, WAIT_MS) != pid ||
	    !RT_EXITED(status) || RT_EXITCODE(status) != 0)
		return 3;
	if (sigq_limit(1) != 0 || sigq_self(SIGQ_RT) != -EAGAIN)
		return 4;
	if (S4(SYS_rt_sigprocmask, SIG_UNBLOCK, &rt, 0, 8) != 0 ||
	    g_sigq_hits != 1 ||
	    S4(SYS_rt_sigprocmask, SIG_BLOCK, &rt, 0, 8) != 0)
		return 5;
	if (sigq_self(SIGQ_RT) != 0)
		return 6;
	return 0;
}

/*
 * sigpending-rlimit (tgkill02): kernel/signal.c __send_signal_locked()
 * charges each queued siginfo to the receiver's real uid against its
 * RLIMIT_SIGPENDING. Past it a real-time tgkill or sigqueue fails with
 * EAGAIN, while kill() still makes the signal pending (without its info)
 * and a standard signal still coalesces into its pending bit.
 */
int ltp_sigpending_rlimit(void)
{
	unsigned long set = SIGBIT(SIGQ_RT) | SIGBIT(SIGUSR1);
	unsigned long pending = 0;
	long pid = S0(SYS_getpid);

	EXPECT(S4(SYS_rt_sigprocmask, SIG_BLOCK, &set, 0, 8), 0);
	EXPECT(sigq_limit(0), 0);
	EXPECT_ERR(S3(SYS_tgkill, pid, S0(SYS_gettid), SIGQ_RT), EAGAIN);
	EXPECT_ERR(sigq_self(SIGQ_RT), EAGAIN);
	EXPECT(S2(SYS_rt_sigpending, &pending, 8), 0);
	EXPECT((long)pending, 0);
	EXPECT(S2(SYS_kill, pid, SIGQ_RT), 0);
	EXPECT(sigq_self(SIGUSR1), 0);
	EXPECT(S2(SYS_rt_sigpending, &pending, 8), 0);
	EXPECT((long)pending, (long)set);
	EXPECT(as_user(sigpending_user, 0), 0);
	return CONF_PASS;
}

/*
 * pipe-many-readers (pipe13): 100 children block in read(2) on one empty
 * pipe. Every one of them sleeps ('S'), however many already do; closing
 * the last writer wakes them all with EOF.
 */
#define PIPE_READERS 100

int ltp_pipe_many_readers(void)
{
	static char path[64];
	static long pids[PIPE_READERS];
	int fds[2];
	int asleep = 0;
	int status;
	int done;
	int i;
	int t;
	char c;

	EXPECT(S2(SYS_pipe2, fds, 0), 0);
	for (i = 0; i < PIPE_READERS; i++)
	{
		OK(pids[i], rt_fork());
		if (pids[i] == 0)
		{
			S1(SYS_close, fds[1]);
			rt_exit(S3(SYS_read, fds[0], &c, 1) == 0 ? 0 : 1);
		}
		path[0] = '\0';
		rt_cat(path, sizeof(path), "/proc/");
		rt_catn(path, sizeof(path), pids[i]);
		rt_cat(path, sizeof(path), "/stat");
		for (t = 0; t < 1000 && proc_state(path) != 'S'; t++)
			rt_sleep_ms(1);
		if (proc_state(path) != 'S')
			break;
		asleep++;
	}
	rt_diag("readers asleep", asleep);
	done = i < PIPE_READERS ? i + 1 : i;
	S1(SYS_close, fds[0]);
	S1(SYS_close, fds[1]);
	for (i = 0; i < done; i++)
	{
		status = -1;
		if (conf_child_status(pids[i], &status, WAIT_MS) != pids[i])
		{
			S2(SYS_kill, pids[i], SIGKILL);
			(void)conf_child_status(pids[i], &status, WAIT_MS);
		}
	}
	CHECK(asleep == PIPE_READERS);
	return CONF_PASS;
}
