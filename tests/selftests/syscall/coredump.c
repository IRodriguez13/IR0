/**
 * IR0 Kernel — Core system software
 * Copyright (C) 2026  Iván Rodriguez
 *
 * File: coredump.c
 * Description: A Core-action signal writes an ELF core and sets WCOREDUMP
 *              only when RLIMIT_CORE allows it (Linux do_coredump()).
 */

/* SPDX-License-Identifier: GPL-3.0-only */

#ifdef IR0_SELFTEST_NOLIBC
#include "ir0/nolibc.h"
#define SYS_prlimit64	261
#define SYS_chdir	49
#define SYS_unlinkat	35
#define SYS_lseek	62
#define SIGQUIT		3
#else
#include <signal.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <unistd.h>
#include <time.h>
#endif

#include "ir0/ksft.h"

#define T_AT_FDCWD	-100
#define T_O_RDONLY	0
#define T_O_WRONLY	1
#define T_O_CREAT	0100
#define T_O_TRUNC	01000
#define T_RLIMIT_CORE	4
#define T_ET_CORE	4
#define T_PT_LOAD	1
#define T_PT_NOTE	4
#define T_NT_PRSTATUS	1
#define T_NT_PRFPREG	2
#define T_NT_PRPSINFO	3
#define T_NT_AUXV	6
#define T_NT_FILE	0x46494c45
#define T_WCOREDUMP(s)	(((s) & 0x80) != 0)

#if defined(__aarch64__)
#define T_EM 183
#else
#define T_EM 62
#endif

struct t_rlimit
{
	unsigned long cur;
	unsigned long max;
};

static unsigned char g_buf[64 * 1024];
static int g_status;

static long t_open(const char *path, int flags)
{
	return syscall(SYS_openat, T_AT_FDCWD, (long)path, flags, 0600);
}

static void t_unlink(const char *path)
{
	(void)syscall(SYS_unlinkat, T_AT_FDCWD, (long)path, 0);
}

static int t_set_core_limit(unsigned long cur)
{
	struct t_rlimit r;

	r.cur = cur;
	r.max = ~0UL;
	return (int)syscall(SYS_prlimit64, 0, T_RLIMIT_CORE, (long)&r, 0);
}

static unsigned long t_u(const unsigned char *p, int n)
{
	unsigned long v = 0;
	int i;

	for (i = n - 1; i >= 0; i--)
		v = (v << 8) | p[i];
	return v;
}

static int t_streq(const char *a, const char *b)
{
	while (*a && *a == *b)
	{
		a++;
		b++;
	}
	return *a == *b;
}

static char *t_utoa(char *out, unsigned long v)
{
	char tmp[24];
	int n = 0;

	do
	{
		tmp[n++] = (char)('0' + v % 10);
		v /= 10;
	} while (v);
	while (n)
		*out++ = tmp[--n];
	*out = '\0';
	return out;
}

/*
 * Fork a child that dies by @sig: sent by the parent (@remote, as LTP
 * kill11 does), by itself, or raised by a NULL write (@fault). Returns the
 * child's pid with its wait status in g_status, or -1.
 */
static int t_crash(int sig, int remote, int fault)
{
	int pid = fork();
	int status = 0;

	if (pid == 0)
	{
		if (fault)
			*(volatile int *)16 = 1;
		if (!remote)
			kill((int)syscall(SYS_getpid), sig);
		for (;;)
		{
			struct timespec ts = { 1, 0 };

			nanosleep(&ts, 0);
		}
	}
	if (pid < 0)
		return -1;
	if (remote)
		kill(pid, sig);
	if (wait4(pid, &status, 0, 0) != pid)
		return -1;
	if (!WIFSIGNALED(status) || WTERMSIG(status) != sig)
		return -1;
	g_status = status;
	return pid;
}

/* Read the whole core at @path into g_buf. Returns its size or -1. */
static long t_read_core(const char *path)
{
	long fd = t_open(path, T_O_RDONLY);
	long len = 0;
	long n;

	if (fd < 0)
		return -1;
	while ((n = read((int)fd, g_buf + len, sizeof(g_buf) - (size_t)len)) > 0)
		len += n;
	close((int)fd);
	return len;
}

/*
 * Check the ELF core: ET_CORE for this ISA, a PT_LOAD, and a PT_NOTE with
 * NT_PRSTATUS (cursig @sig, pid @pid), NT_PRPSINFO, NT_AUXV, NT_FILE and
 * NT_PRFPREG, the notes Linux elf_core_dump() writes.
 */
static int t_core_ok(long len, int sig, int pid)
{
	unsigned long phoff;
	unsigned int phnum;
	unsigned int i;
	unsigned int seen = 0;
	int loads = 0;

	if (len < 64 || g_buf[0] != 0x7f || g_buf[1] != 'E' ||
	    t_u(g_buf + 16, 2) != T_ET_CORE || t_u(g_buf + 18, 2) != T_EM)
		return 0;
	phoff = t_u(g_buf + 32, 8);
	phnum = (unsigned int)t_u(g_buf + 56, 2);
	if (phoff + phnum * 56UL > (unsigned long)len)
		return 0;
	for (i = 0; i < phnum; i++)
	{
		const unsigned char *ph = g_buf + phoff + i * 56UL;
		unsigned long off = t_u(ph + 8, 8);
		unsigned long sz = t_u(ph + 32, 8);
		unsigned long at;

		if (t_u(ph, 4) == T_PT_LOAD)
			loads++;
		if (t_u(ph, 4) != T_PT_NOTE || off + sz > (unsigned long)len)
			continue;
		for (at = off; at + 12 <= off + sz;)
		{
			unsigned long nsz = t_u(g_buf + at, 4);
			unsigned long dsz = t_u(g_buf + at + 4, 4);
			unsigned long type = t_u(g_buf + at + 8, 4);
			const unsigned char *desc = g_buf + at + 12 + ((nsz + 3) & ~3UL);

			if (type == T_NT_PRSTATUS && t_u(desc + 12, 2) == (unsigned long)sig &&
			    t_u(desc + 32, 4) == (unsigned long)pid)
				seen |= 1;
			if (type == T_NT_PRPSINFO)
				seen |= 2;
			if (type == T_NT_AUXV && dsz >= 16)
				seen |= 4;
			if (type == T_NT_FILE)
				seen |= 8;
			if (type == T_NT_PRFPREG && dsz >= 512)
				seen |= 16;
			at += 12 + ((nsz + 3) & ~3UL) + ((dsz + 3) & ~3UL);
		}
	}
	return seen == 31 && loads > 0;
}

static int t_write_pattern(const char *pat)
{
	long fd = t_open("/proc/sys/kernel/core_pattern", T_O_WRONLY | T_O_TRUNC);
	long n = 0;

	if (fd < 0)
		return -1;
	while (pat[n])
		n++;
	n = write((int)fd, pat, (size_t)n);
	close((int)fd);
	return n > 0 ? 0 : -1;
}

int main(void)
{
	char name[64];
	char *p;
	long st;
	int ok;

	ksft_set_plan(6);
	(void)syscall(SYS_mkdirat, T_AT_FDCWD, (long)"/proc", 0555);
	(void)syscall(SYS_mount, (long)"proc", (long)"/proc", (long)"proc", 0, 0);
	(void)syscall(SYS_mkdirat, T_AT_FDCWD, (long)"/tmp", 01777);
	/* A core spans the address space: keep it off the small root disk. */
	(void)syscall(SYS_mount, (long)"tmpfs", (long)"/tmp", (long)"tmpfs", 0, 0);
	(void)syscall(SYS_chdir, (long)"/tmp");
	(void)t_write_pattern("core");
	t_unlink("core");

	/* 1: RLIMIT_CORE 0: no core, no WCOREDUMP. */
	t_set_core_limit(0);
	st = t_crash(SIGQUIT, 1, 0);
	ok = st >= 0 && !T_WCOREDUMP(g_status) && t_open("core", T_O_RDONLY) < 0;
	ksft_test_result(ok, "coredump_rlimit_zero");

	/* 2: a remote SIGQUIT writes ./core and sets WCOREDUMP. */
	t_set_core_limit(64UL << 20);
	st = t_crash(SIGQUIT, 1, 0);
	ok = st >= 0 && T_WCOREDUMP(g_status) &&
	     t_core_ok(t_read_core("core"), SIGQUIT, (int)st);
	ksft_test_result(ok, "coredump_remote_sigquit");
	t_unlink("core");

	/* 3: a real fault dumps SIGSEGV. */
	st = t_crash(SIGSEGV, 0, 1);
	ok = st >= 0 && T_WCOREDUMP(g_status) &&
	     t_core_ok(t_read_core("core"), SIGSEGV, (int)st);
	ksft_test_result(ok, "coredump_fault_sigsegv");
	t_unlink("core");

	/* 4: a Term signal never dumps. */
	st = t_crash(SIGTERM, 1, 0);
	ok = st >= 0 && !T_WCOREDUMP(g_status) && t_open("core", T_O_RDONLY) < 0;
	ksft_test_result(ok, "coredump_term_no_core");

	/* 5: core_pattern %p and %s name the file; self-sent SIGABRT. */
	ok = t_write_pattern("core.%p.%s") == 0;
	st = ok ? t_crash(SIGABRT, 0, 0) : -1;
	p = name;
	*p++ = 'c'; *p++ = 'o'; *p++ = 'r'; *p++ = 'e'; *p++ = '.';
	p = t_utoa(p, (unsigned long)st);
	*p++ = '.';
	t_utoa(p, SIGABRT);
	ok = ok && st >= 0 && T_WCOREDUMP(g_status) &&
	     t_core_ok(t_read_core(name), SIGABRT, (int)st);
	ksft_test_result(ok, "coredump_pattern_pid_sig");
	t_unlink(name);
	(void)t_write_pattern("core");

	/* 6: the default pattern reads back as "core". */
	{
		long fd = t_open("/proc/sys/kernel/core_pattern", T_O_RDONLY);
		char buf[16];
		long n = fd >= 0 ? read((int)fd, buf, sizeof(buf) - 1) : -1;

		if (fd >= 0)
			close((int)fd);
		if (n > 0 && buf[n - 1] == '\n')
			n--;
		if (n >= 0)
			buf[n] = '\0';
		ksft_test_result(n == 4 && t_streq(buf, "core"),
				 "coredump_pattern_default");
	}
	{
		/* As init, let the console drain before the exit. */
		struct timespec ts = { 1, 0 };

		nanosleep(&ts, 0);
	}
	return ksft_exit();
}
