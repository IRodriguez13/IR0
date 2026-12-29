/**
 * IR0 Kernel — Core system software
 * Copyright (C) 2026  Iván Rodriguez
 *
 * File: conformance.c
 * Description: Guest-side conformance runner (/sbin/init). Runs every case in
 *              suite.h in its own child and working directory, then the
 *              binaries listed in /ltp/manifest (LTP) and /ksft/manifest
 *              (kselftests) when the image carries them, and prints one KTAP
 *              line per case:
 *
 *                ok N name                      PASS
 *                not ok N name                  FAIL
 *                ok N name # SKIP TCONF ...     not supported (TCONF)
 *                not ok N name # ERROR BROK ... crashed, hung, or bad exit
 *
 *              The host side (tests/tools/ir0_conformance.py) compares the
 *              result against the checked-in baseline.
 */

/* SPDX-License-Identifier: GPL-3.0-only */

#include "conf.h"

#include <dirent.h>
#include <elf.h>
#include <sys/stat.h>
#include <sys/time.h>

/* Ceiling only; procfs_loadavg_runqueue may need six LOAD_FREQ periods. */
#define CASE_TIMEOUT_MS 45000L
#define BIN_TIMEOUT_MS 60000L
#define BIN_MAX 256
#define BIN_NAME_MAX 48
#define MANIFEST_MAX 4096
/* The selection of a filtered run (ir0_conformance.py --only). */
#define ONLY_PATH "/conf-only"
/* The names of the whole suite fit, with room for as many again. */
#define ONLY_MAX 65536
#define RESULT_BROK 3

/* LTP exit status bits (include/tst_res_flags.h). */
#define LTP_TFAIL 1
#define LTP_TBROK 2
#define LTP_TCONF 32

/* kselftest exit codes (tools/testing/selftests/kselftest.h). */
#define KSFT_PASS 0
#define KSFT_FAIL 1
#define KSFT_SKIP 4

struct conf_entry
{
	const char *name;
	int (*fn)(void);
};

#undef CONF_CASE
#define CONF_CASE(name) { #name, name },
static const struct conf_entry g_cases[] = {
#include CONF_CASE_LIST
};
#define NCASES (sizeof(g_cases) / sizeof(g_cases[0]))

/* This image's ELF header in memory (the linker defines it). */
extern const unsigned char __ehdr_start[];

const char *conf_self = "/sbin/init";
int conf_guest;
static char g_base[128];
/*
 * A suite of test binaries the image may carry: <root>/manifest names them,
 * one per line, and <root>/bin holds them. Each runs as a child, in its own
 * directory; its exit status is the verdict.
 */
struct bin_suite
{
	const char *root;
	const char *prefix;	/* of the case names */
	const char *path_env;
	/* Its output goes to a file, shown (as diagnostics) only on failure:
	 * a kselftest prints KTAP lines of its own. */
	int capture;
	int (*verdict)(int code, const char **why);
};

static int ltp_verdict(int code, const char **why);
static int ksft_verdict(int code, const char **why);

static const struct bin_suite g_suites[] = {
	{ "/ltp", "ltp_", "PATH=/ltp/bin:/bin:/sbin", 0, ltp_verdict },
	{ "/ksft", "ksft_", "PATH=/bin:/sbin", 1, ksft_verdict },
};
#define NSUITES (sizeof(g_suites) / sizeof(g_suites[0]))

static char g_bin_names[BIN_MAX][BIN_NAME_MAX];
static unsigned char g_bin_suite[BIN_MAX];
static unsigned int g_nbins;
static unsigned int g_count[4];
static unsigned int g_index;
/* The names a filtered run takes, one a line; g_only_len < 0: every case. */
static char g_only[ONLY_MAX];
static long g_only_len = -1;

static void line_begin(char *line, size_t cap, int ok, const char *prefix,
		       const char *name)
{
	line[0] = '\0';
	rt_cat(line, cap, ok ? "ok " : "not ok ");
	rt_catn(line, cap, (long)++g_index);
	rt_cat(line, cap, " ");
	rt_cat(line, cap, prefix);
	rt_cat(line, cap, name);
}

/* result: CONF_PASS/FAIL/TCONF or RESULT_BROK with why/val as detail. */
static void report(const char *prefix, const char *name, int result,
		   const char *why, long val)
{
	static long last_ms;
	char line[192];
	long now = rt_now_ms();

	line_begin(line, sizeof(line), result == CONF_PASS || result == CONF_TCONF,
		   prefix, name);
	if (result == CONF_TCONF)
	{
		rt_cat(line, sizeof(line), " # SKIP TCONF");
	}
	else if (result == RESULT_BROK)
	{
		rt_cat(line, sizeof(line), " # ERROR BROK ");
		rt_cat(line, sizeof(line), why);
		rt_catn(line, sizeof(line), val);
	}
	rt_cat(line, sizeof(line), "\n");
	/* What the case took (since the previous report): the slow ones. */
	rt_cat(line, sizeof(line), "# ms ");
	rt_catn(line, sizeof(line), last_ms ? now - last_ms : 0);
	rt_cat(line, sizeof(line), "\n");
	last_ms = now;
	rt_puts(line);
	g_count[result]++;
}

int conf_check(long got, long want, const char *what, int line)
{
	if (got == want)
		return CONF_PASS;
	rt_puts("# at line ");
	rt_putn(line);
	rt_puts(": ");
	rt_puts(what);
	rt_puts("\n");
	rt_diag("got", got);
	rt_diag("want", want);
	if (got == -ENOSYS)
		return CONF_TCONF;
	return CONF_FAIL;
}

int conf_check_ok(long got, const char *what, int line)
{
	if (got >= 0 || (got < -4095 && got != -ENOSYS))
		return CONF_PASS;
	rt_puts("# at line ");
	rt_putn(line);
	rt_puts(": ");
	rt_puts(what);
	rt_puts("\n");
	rt_diag("errno", -got);
	return got == -ENOSYS ? CONF_TCONF : CONF_FAIL;
}

int conf_check_cond(int cond, const char *what, int line)
{
	if (cond)
		return CONF_PASS;
	rt_puts("# at line ");
	rt_putn(line);
	rt_puts(": CHECK(");
	rt_puts(what);
	rt_puts(")\n");
	return CONF_FAIL;
}

long conf_creat(const char *path, const char *data)
{
	long fd = S4(SYS_openat, AT_FDCWD, path, O_CREAT | O_TRUNC | O_RDWR,
		     0644);

	if (fd < 0)
		return fd;
	if (data)
	{
		long n = (long)rt_strlen(data);
		long w = S3(SYS_write, fd, data, n);

		if (w != n)
		{
			(void)S1(SYS_close, fd);
			return w < 0 ? w : -EIO;
		}
	}
	return fd;
}

/*
 * Wait for pid with a bound. Returns the pid on success, -ETIMEDOUT after
 * killing a child that outlived timeout_ms, or the wait4 error.
 */
long conf_child_status(long pid, int *status, long timeout_ms)
{
	long start = rt_now_ms();
	long ret;

	for (;;)
	{
		ret = rt_wait(pid, status, WNOHANG);
		if (ret != 0)
			return ret;
		if (start >= 0 && rt_now_ms() - start > timeout_ms)
			break;
		rt_sleep_ms(2);
	}
	(void)S2(SYS_kill, pid, SIGKILL);
	ret = rt_wait(pid, status, 0);
	return ret < 0 ? ret : -ETIMEDOUT;
}

static void case_dir(char *out, size_t cap, unsigned int idx)
{
	out[0] = '\0';
	rt_cat(out, cap, g_base);
	rt_cat(out, cap, "/c");
	rt_catn(out, cap, (long)idx);
}

static void run_case(const struct conf_entry *c, unsigned int idx)
{
	char dir[160];
	int status = 0;
	long pid;
	long ret;

	case_dir(dir, sizeof(dir), idx);
	(void)S3(SYS_mkdirat, AT_FDCWD, dir, 0755);
	pid = rt_fork();
	if (pid < 0)
	{
		report("", c->name, RESULT_BROK, "fork_errno=", -pid);
		return;
	}
	if (pid == 0)
	{
		if (S1(SYS_chdir, dir) != 0)
			rt_exit(100);
		(void)S1(SYS_umask, 022);
		rt_exit(c->fn());
	}
	ret = conf_child_status(pid, &status, CASE_TIMEOUT_MS);
	if (ret == -ETIMEDOUT)
		report("", c->name, RESULT_BROK, "timeout_ms=", CASE_TIMEOUT_MS);
	else if (ret != pid)
		report("", c->name, RESULT_BROK, "wait_ret=", ret);
	else if (RT_SIGNALED(status))
		report("", c->name, RESULT_BROK, "signal=", RT_TERMSIG(status));
	else if (!RT_EXITED(status) || RT_EXITCODE(status) > CONF_TCONF)
		report("", c->name, RESULT_BROK, "status=", status);
	else
		report("", c->name, RT_EXITCODE(status), "", 0);
	rt_rmtree(AT_FDCWD, dir, 0);
}

static int ltp_verdict(int code, const char **why)
{
	*why = "ltp_exit=";
	if (code == 0)
		return CONF_PASS;
	if (code & LTP_TBROK)
		return RESULT_BROK;
	if (code & LTP_TFAIL)
		return CONF_FAIL;
	if (code & LTP_TCONF)
		return CONF_TCONF;
	return RESULT_BROK;
}

static int ksft_verdict(int code, const char **why)
{
	*why = "ksft_exit=";
	if (code == KSFT_PASS)
		return CONF_PASS;
	if (code == KSFT_SKIP)
		return CONF_TCONF;
	if (code == KSFT_FAIL)
		return CONF_FAIL;
	return RESULT_BROK;
}

/* Append the names <suite>/manifest lists. */
static void bins_load(unsigned int suite)
{
	static char file[MANIFEST_MAX];
	char path[64];
	unsigned int len = 0;
	long fd;
	long n;
	long i;

	path[0] = '\0';
	rt_cat(path, sizeof(path), g_suites[suite].root);
	rt_cat(path, sizeof(path), "/manifest");
	fd = S4(SYS_openat, AT_FDCWD, path, O_RDONLY, 0);
	if (fd < 0)
		return;
	n = S3(SYS_read, fd, file, sizeof(file) - 1);
	(void)S1(SYS_close, fd);
	for (i = 0; i <= n && g_nbins < BIN_MAX; i++)
	{
		char ch = i < n ? file[i] : '\n';

		if (ch == '\n' || ch == '\r')
		{
			if (len)
			{
				g_bin_names[g_nbins][len] = '\0';
				g_bin_suite[g_nbins++] = (unsigned char)suite;
			}
			len = 0;
		}
		else if (len + 1 < BIN_NAME_MAX)
		{
			g_bin_names[g_nbins][len++] = ch;
		}
	}
}

/* A filtered run names its cases in ONLY_PATH; without it, all run. */
static void only_load(void)
{
	long fd = S4(SYS_openat, AT_FDCWD, ONLY_PATH, O_RDONLY, 0);
	long n;

	if (fd < 0)
		return;
	n = S3(SYS_read, fd, g_only, sizeof(g_only) - 1);
	(void)S1(SYS_close, fd);
	if (n == (long)sizeof(g_only) - 1)
	{
		rt_puts("# " ONLY_PATH " does not fit: no case runs\n");
		n = 0;
	}
	g_only_len = n > 0 ? n : 0;
	g_only[g_only_len] = '\0';
}

/* Does this run take the case @prefix@name? */
static int only_wants(const char *prefix, const char *name)
{
	size_t pl = rt_strlen(prefix);
	size_t nl = rt_strlen(name);
	long at = 0;

	if (g_only_len < 0)
		return 1;
	while (at < g_only_len)
	{
		long end = at;

		while (end < g_only_len && g_only[end] != '\n')
			end++;
		if ((size_t)(end - at) == pl + nl && rt_memeq(g_only + at, prefix, pl) &&
		    rt_memeq(g_only + at + pl, name, nl))
			return 1;
		at = end + 1;
	}
	return 0;
}

/* A failed binary's captured output, as KTAP diagnostic lines. */
static void bin_show_output(const char *path)
{
	char buf[256];
	int at_line = 1;
	long fd = S4(SYS_openat, AT_FDCWD, path, O_RDONLY, 0);
	long n;
	long i;

	if (fd < 0)
		return;
	while ((n = S3(SYS_read, fd, buf, sizeof(buf))) > 0)
	{
		for (i = 0; i < n; i++)
		{
			if (at_line)
				rt_puts("# ");
			(void)S3(SYS_write, 1, &buf[i], 1);
			at_line = buf[i] == '\n';
		}
	}
	if (!at_line)
		rt_puts("\n");
	(void)S1(SYS_close, fd);
}

static void run_bin(unsigned int idx, unsigned int nr)
{
	const struct bin_suite *st = &g_suites[g_bin_suite[idx]];
	const char *name = g_bin_names[idx];
	char dir[160];
	char path[112];
	char out[176];
	char envtmp[176];
	char envroot[64];
	char *argv[2];
	char *envp[4];
	const char *why = "";
	int status = 0;
	int result;
	long pid;
	long ret;
	int code;

	case_dir(dir, sizeof(dir), nr);
	(void)S3(SYS_mkdirat, AT_FDCWD, dir, 0755);
	path[0] = '\0';
	rt_cat(path, sizeof(path), st->root);
	rt_cat(path, sizeof(path), "/bin/");
	rt_cat(path, sizeof(path), name);
	out[0] = '\0';
	rt_cat(out, sizeof(out), dir);
	rt_cat(out, sizeof(out), "/.out");
	envtmp[0] = '\0';
	rt_cat(envtmp, sizeof(envtmp), "TMPDIR=");
	rt_cat(envtmp, sizeof(envtmp), dir);
	/* LTPROOT=/ltp; harmless for the other suites. */
	envroot[0] = '\0';
	rt_cat(envroot, sizeof(envroot), "LTPROOT=");
	rt_cat(envroot, sizeof(envroot), st->root);
	argv[0] = path;
	argv[1] = 0;
	envp[0] = envtmp;
	envp[1] = envroot;
	envp[2] = (char *)st->path_env;
	envp[3] = 0;
	pid = rt_fork();
	if (pid == 0)
	{
		(void)S1(SYS_chdir, dir);
		if (st->capture)
		{
			long fd = S4(SYS_openat, AT_FDCWD, out,
				     O_WRONLY | O_CREAT | O_TRUNC, 0644);

			if (fd >= 0)
			{
				(void)S3(SYS_dup3, fd, 1, 0);
				(void)S3(SYS_dup3, fd, 2, 0);
				(void)S1(SYS_close, fd);
			}
		}
		ret = S3(SYS_execve, path, argv, envp);
		rt_exit(ret == -ENOENT ? 127 : 126);
	}
	if (pid < 0)
	{
		report(st->prefix, name, RESULT_BROK, "fork_errno=", -pid);
		return;
	}
	ret = conf_child_status(pid, &status, BIN_TIMEOUT_MS);
	if (ret == -ETIMEDOUT)
		report(st->prefix, name, RESULT_BROK, "timeout_ms=", BIN_TIMEOUT_MS);
	else if (ret != pid)
		report(st->prefix, name, RESULT_BROK, "wait_ret=", ret);
	else if (RT_SIGNALED(status))
		report(st->prefix, name, RESULT_BROK, "signal=", RT_TERMSIG(status));
	else
	{
		code = RT_EXITCODE(status);
		if (code == 126 || code == 127)
			result = RESULT_BROK, why = "exec_status=";
		else
			result = st->verdict(code, &why);
		if (result != CONF_PASS && st->capture)
			bin_show_output(out);
		report(st->prefix, name, result, result == CONF_PASS ? "" : why,
		       result == CONF_PASS ? 0 : code);
	}
	rt_rmtree(AT_FDCWD, dir, 0);
}

/* Re-exec helper for the exec cases: exit status is the verdict. */
/* @path ran: what the kernel calls this process and its file. */
static int probe_names(const char *path, char **envp)
{
	static char exe[256];
	static char want[256];
	const char *base = path;
	const char *c;
	unsigned long *aux;
	char comm[32];
	long fd;
	long n;

	for (c = path; *c; c++)
	{
		if (*c == '/')
			base = c + 1;
	}
	fd = S4(SYS_openat, AT_FDCWD, "/proc/self/comm", O_RDONLY, 0);
	n = fd < 0 ? fd : S3(SYS_read, fd, comm, sizeof(comm) - 1);
	if (n <= 0)
		return 1;
	comm[n - 1] = '\0';
	if (!rt_streq(comm, base))
		return 2;
	while (*envp)
		envp++;
	for (aux = (unsigned long *)(envp + 1); aux[0] != AT_NULL; aux += 2)
	{
		if (aux[0] == AT_EXECFN)
			break;
	}
	if (aux[0] != AT_EXECFN)
		return 3;
	if (!rt_streq((const char *)aux[1], path))
		return 4;
	/* /proc/self/exe is the file, not the symlink that led to it. */
	n = S4(SYS_readlinkat, AT_FDCWD, "/proc/self/exe", exe, sizeof(exe) - 1);
	if (n <= 0)
		return 5;
	exe[n] = '\0';
	n = S2(SYS_getcwd, want, sizeof(want) - 8);
	if (n <= 0)
		return 6;
	rt_cat(want, sizeof(want), "/target");
	return rt_streq(exe, want) ? 0 : 7;
}

/* The program of mm_brk_large: its exit status. */
static int large_heap(void)
{
	const long page = RT_PAGE;
	const long pages = 8192;
	long start;
	long cur;
	long i;

	cur = S1(SYS_brk, 0);
	start = (cur + page - 1) & ~(page - 1);
	if (S1(SYS_brk, start + pages * page) != start + pages * page)
		return 2;
	for (i = 0; i < pages; i++)
	{
		if (*(volatile long *)(start + i * page) != 0)
			return 3;
		*(volatile long *)(start + i * page) = i;
	}
	for (i = 0; i < pages; i++)
	{
		if (*(volatile long *)(start + i * page) != i)
			return 4;
	}
	return S1(SYS_brk, cur) == cur ? 0 : 5;
}

static int probe(int argc, char **argv)
{
	long v = argc > 3 ? rt_atol(argv[3]) : 0;

	if (argc < 3)
		return 99;
	if (rt_streq(argv[2], "exit"))
		return (int)v;
	if (rt_streq(argv[2], "fdclosed"))
		return S2(SYS_fcntl, v, F_GETFD) == -EBADF ? 0 : 1;
	if (rt_streq(argv[2], "fdopen"))
		return S2(SYS_fcntl, v, F_GETFD) >= 0 ? 0 : 1;
	if (rt_streq(argv[2], "argv"))
		return argc == 5 && rt_streq(argv[4], "last") ? 0 : 1;
	if (rt_streq(argv[2], "argc"))
		return argc == v && rt_streq(argv[argc - 1], "last") ? 0 : 1;
	if (rt_streq(argv[2], "leader"))
	{
		/* pid and tid are v, and the thread argv[4] is gone. */
		if (S0(SYS_getpid) != v || S0(SYS_gettid) != v)
			return 1;
		return argc == 5 &&
		       S2(SYS_tkill, rt_atol(argv[4]), 0) == -ESRCH ? 0 : 2;
	}
#ifdef CONF_SUITE_PROBES
	if (rt_streq(argv[2], "x86-segments"))
		return x86_seg_exec_probe();
	if (rt_streq(argv[2], "seccomp"))
		return seccomp_exec_probe();
#endif
	if (rt_streq(argv[2], "heap"))
		return large_heap();
	if (rt_streq(argv[2], "itimer"))
	{
		/* ITIMER_REAL still runs: 0 < it_value <= v seconds. */
		struct itimerval it;

		if (S2(SYS_getitimer, ITIMER_REAL, &it) != 0)
			return 2;
		return it.it_value.tv_sec * 1000000L + it.it_value.tv_usec > 0 &&
		       it.it_value.tv_sec <= v ? 0 : 1;
	}
	if (rt_streq(argv[2], "signals"))
	{
		/*
		 * The caller ignores SIGUSR1, caught SIGUSR2 and left SIGTERM
		 * blocked and pending.
		 */
		struct ksigaction old;
		unsigned long set = 0;

		if (S4(SYS_rt_sigaction, SIGUSR1, 0, &old, 8) != 0 ||
		    old.handler != (void *)SIG_IGN)
			return 1;
		if (S4(SYS_rt_sigaction, SIGUSR2, 0, &old, 8) != 0 ||
		    old.handler != (void *)SIG_DFL || old.flags != 0)
			return 2;
		if (S2(SYS_rt_sigpending, &set, 8) != 0 ||
		    !(set & (1UL << (SIGTERM - 1))))
			return 3;
		if (S4(SYS_rt_sigprocmask, SIG_BLOCK, 0, &set, 8) != 0 ||
		    set != 1UL << (SIGTERM - 1))
			return 4;
		return S2(SYS_kill, S0(SYS_getpid), SIGUSR1) == 0 ? 0 : 5;
	}
	if (rt_streq(argv[2], "noenv"))
	{
		/* v images to go: the last one gets a NULL envp. */
		char *left[] = { argv[0], argv[1], argv[2], (char *)"0", 0 };

		if (v == 0)
			return argv[argc + 1] ? 1 : 0;
		if (!argv[argc + 1])
			return 2;
		S3(SYS_execve, conf_self, left, 0);
		return 3;
	}
	if (rt_streq(argv[2], "names") && argc == 5)
		return probe_names(argv[4], argv + argc + 1);
	if (rt_streq(argv[2], "setid"))
	{
		/* Root if this image is the marked one, else the caller. */
		const unsigned char *ehdr = __ehdr_start;

		return (S0(SYS_geteuid) == 0) == (ehdr[EI_NIDENT - 1] == 'S')
			       ? 0 : 1;
	}
	if (rt_streq(argv[2], "euid"))
		return S0(SYS_geteuid) == v ? 0 : 1;
	if (rt_streq(argv[2], "sleep"))
	{
		rt_sleep_ms(v);
		return 0;
	}
	if (rt_streq(argv[2], "arglen"))
		return argc == 5 && (long)rt_strlen(argv[4]) == v ? 0 : 1;
	if (rt_streq(argv[2], "lflag_clear"))
	{
		/* TCGETS on stdin; c_lflag (word 3) has none of the bits in v. */
		unsigned int term[16];

		if (S3(SYS_ioctl, 0, 0x5401, term) != 0)
			return 2;
		return (term[3] & (unsigned int)v) == 0 ? 0 : 1;
	}
	if (rt_streq(argv[2], "caps"))
	{
		/*
		 * capget(2) after exec: bit 0 effective set nonempty, 1
		 * permitted nonempty, 2 effective == permitted, 3 bit v
		 * effective, 4 permitted holds capabilities 0..40.
		 */
		unsigned int hdr[2] = { 0x20080522, 0 };
		unsigned int d[6];
		unsigned long e, p;

		if (S2(SYS_capget, hdr, d) != 0)
			return 99;
		e = d[0] | (unsigned long)d[3] << 32;
		p = d[1] | (unsigned long)d[4] << 32;
		return (e != 0) | (p != 0) << 1 | (e == p) << 2 |
		       (int)((e >> v) & 1) << 3 |
		       ((p & 0x1ffffffffffUL) == 0x1ffffffffffUL) << 4;
	}
	if (rt_streq(argv[2], "links") && argc == 5)
	{
		/* exe is argv[4], cwd is getcwd(), root is "/". */
		static char a[4096];
		static char b[4096];
		long n;

		n = S4(SYS_readlinkat, AT_FDCWD, "/proc/self/exe", a, sizeof(a) - 1);
		if (n < 0)
			return 3;
		a[n] = '\0';
		if (!rt_streq(a, argv[4]))
			return 4;
		n = S4(SYS_readlinkat, AT_FDCWD, "/proc/self/cwd", a, sizeof(a) - 1);
		if (n < 0)
			return 5;
		a[n] = '\0';
		if (S2(SYS_getcwd, b, sizeof(b)) <= 0 || !rt_streq(a, b))
			return 6;
		n = S4(SYS_readlinkat, AT_FDCWD, "/proc/self/root", a, sizeof(a) - 1);
		if (n < 0)
			return 7;
		a[n] = '\0';
		return rt_streq(a, "/") ? 0 : 8;
	}
	return 98;
}

int rt_main(int argc, char **argv)
{
	unsigned int planned = 0;
	unsigned int i;
	long pid = S0(SYS_getpid);

	/*
	 * execve(2) with an empty argv (ltp_execve_argc0): Linux hands the
	 * image argv { "" }, so argc is 1 and argv[0] is empty.
	 */
	if (argc == 0 || (argc == 1 && argv[0] && !argv[0][0]))
		return argc == 1 ? CONF_ARGC0_PROBE_OK : CONF_ARGC0_PROBE_OK + 1;

	conf_guest = pid == 1;

	if (argc > 0 && argv[0] && argv[0][0] == '/')
		conf_self = argv[0];
	if (argc > 1 && rt_streq(argv[1], "--probe"))
		return probe(argc, argv);

	/* Host runs (not init) may name a scratch base: conformance <dir>. */
	g_base[0] = '\0';
	rt_cat(g_base, sizeof(g_base),
	       argc > 1 && argv[1][0] == '/' ? argv[1] : "/tmp");
	rt_cat(g_base, sizeof(g_base), "/ir0conf.");
	rt_catn(g_base, sizeof(g_base), pid);
	(void)S3(SYS_mkdirat, AT_FDCWD, g_base, 0755);

	for (i = 0; i < NSUITES; i++)
		bins_load((unsigned int)i);
	only_load();
	for (i = 0; i < NCASES; i++)
		planned += only_wants("", g_cases[i].name);
	for (i = 0; i < g_nbins; i++)
		planned += only_wants(g_suites[g_bin_suite[i]].prefix, g_bin_names[i]);
	rt_puts("KTAP version 1\n");
	rt_puts("# IR0 conformance machine=" RT_MACHINE "\n");
	if (g_only_len >= 0)
		rt_puts("# IR0_CONFORMANCE_FILTERED\n");
	rt_puts("1..");
	rt_putn((long)planned);
	rt_puts("\n");
	for (i = 0; i < NCASES; i++)
		if (only_wants("", g_cases[i].name))
			run_case(&g_cases[i], i);
	for (i = 0; i < g_nbins; i++)
		if (only_wants(g_suites[g_bin_suite[i]].prefix, g_bin_names[i]))
			run_bin((unsigned int)i, (unsigned int)(NCASES + i));
	rt_rmtree(AT_FDCWD, g_base, 0);

	rt_puts("# IR0_CONFORMANCE_SUMMARY pass=");
	rt_putn(g_count[CONF_PASS]);
	rt_puts(" fail=");
	rt_putn(g_count[CONF_FAIL]);
	rt_puts(" tconf=");
	rt_putn(g_count[CONF_TCONF]);
	rt_puts(" brok=");
	rt_putn(g_count[RESULT_BROK]);
	rt_puts("\nIR0_CONFORMANCE_DONE\n");
	if (pid != 1)
		return g_count[CONF_FAIL] || g_count[RESULT_BROK] ? 1 : 0;
	/* As init: stay alive so the host autokill sees the done tag. */
	for (;;)
		rt_sleep_ms(1000);
}
