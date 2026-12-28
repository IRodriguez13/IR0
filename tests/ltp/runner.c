/**
 * IR0 Kernel — Core system software
 * Copyright (C) 2026  Iván Rodriguez
 *
 * File: runner.c
 * Description: PID 1 that runs a list of LTP tests with a per-test timeout.
 *
 * Reads /ltp/runlist: "@timeout SEC" sets the per-test limit, every other
 * non-comment line is "TAG PATH ARGV0 [ARGS...]". Each test runs in its own
 * process group. One line per event goes to stdout:
 *
 *   LTP_BEGIN <tag>
 *   LTP_RESULT <tag> <PASS|FAIL|BROK|TWARN|TCONF|HANG> exit=N sig=N ms=N
 *   LTP_RUN_DONE total=N
 *
 * tests/tools/ltp_harness.py turns those lines into ltp_results.tsv.
 */

/* SPDX-License-Identifier: GPL-3.0-only */

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mount.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#define RUNLIST "/ltp/runlist"
#define ALIASES "/ltp/aliases"
#define MAX_LINE 512
#define MAX_ARGS 16
#define KILL_GRACE_MS 5000
#define POLL_MS 20

/* LTP exit status bits (include/tst_res_flags.h). */
#define LTP_TFAIL 1
#define LTP_TBROK 2
#define LTP_TWARN 4
#define LTP_TCONF 32

static char *const test_env[] = {
	"PATH=/tmp/ltproot/testcases/bin:/ltp/bin",
	"TMPDIR=/tmp",
	"LTPROOT=/tmp/ltproot",
	"HOME=/tmp",
	"LTP_COLORIZE_OUTPUT=0",
	NULL,
};

/* A leading newline separates our line from unterminated test output. */
static void emit(const char *fmt, ...)
{
	char line[MAX_LINE + 64];
	va_list ap;
	int len;

	line[0] = '\n';
	va_start(ap, fmt);
	len = vsnprintf(line + 1, sizeof(line) - 2, fmt, ap);
	va_end(ap);
	if (len < 0)
		return;
	if ((size_t)len > sizeof(line) - 3)
		len = (int)(sizeof(line) - 3);
	line[1 + len] = '\n';
	(void)write(STDOUT_FILENO, line, (size_t)len + 2);
}

static long now_ms(void)
{
	struct timespec ts;

	clock_gettime(CLOCK_MONOTONIC, &ts);
	return ts.tv_sec * 1000L + ts.tv_nsec / 1000000L;
}

static void sleep_ms(long ms)
{
	struct timespec ts = { ms / 1000, (ms % 1000) * 1000000L };

	while (nanosleep(&ts, &ts) != 0 && errno == EINTR)
		;
}

static const char *classify(int status)
{
	int code;

	if (WIFSIGNALED(status))
		return "BROK";
	code = WEXITSTATUS(status);
	if (code == 0)
		return "PASS";
	if (code & ~(LTP_TFAIL | LTP_TBROK | LTP_TWARN | LTP_TCONF))
		return "BROK";
	if (code & LTP_TBROK)
		return "BROK";
	if (code & LTP_TFAIL)
		return "FAIL";
	if (code & LTP_TWARN)
		return "TWARN";
	return "TCONF";
}

/*
 * PID 1 also inherits every orphan, so reap any child and report whether
 * @pid itself was collected.
 */
static int reap(pid_t pid, int *status)
{
	pid_t got;
	int st;

	while ((got = waitpid(-1, &st, WNOHANG)) > 0)
	{
		if (got == pid)
		{
			*status = st;
			return 1;
		}
	}
	return 0;
}

static void run_one(const char *tag, const char *path, char **argv,
		    long timeout_ms)
{
	const char *verdict;
	long start;
	int status = 0;
	int done;
	pid_t pid;

	emit("LTP_BEGIN %s", tag);
	start = now_ms();
	pid = fork();
	if (pid < 0)
	{
		emit("LTP_RESULT %s BROK exit=-1 sig=0 ms=0", tag);
		return;
	}
	if (pid == 0)
	{
		setpgid(0, 0);
		execve(path, argv, test_env);
		_exit(127);
	}
	setpgid(pid, pid);

	done = 0;
	while (!(done = reap(pid, &status)) && now_ms() - start < timeout_ms)
		sleep_ms(POLL_MS);
	if (!done)
	{
		long kill_at = now_ms();

		kill(-pid, SIGKILL);
		kill(pid, SIGKILL);
		while (!(done = reap(pid, &status)) &&
		       now_ms() - kill_at < KILL_GRACE_MS)
			sleep_ms(POLL_MS);
		/* Killed on timeout: LTP itself reports this as TBROK. */
		verdict = done ? "BROK" : "HANG";
		emit("LTP_RESULT %s %s exit=-1 sig=%d ms=%ld timeout=1", tag,
		     verdict, SIGKILL, now_ms() - start);
		return;
	}
	verdict = classify(status);
	emit("LTP_RESULT %s %s exit=%d sig=%d ms=%ld", tag, verdict,
	     WIFEXITED(status) ? WEXITSTATUS(status) : -1,
	     WIFSIGNALED(status) ? WTERMSIG(status) : 0, now_ms() - start);
}

/*
 * Leak probe after each test: live tasks by state and free memory, from
 * /proc. A task still running after its test ended is named, so a leaked
 * spinner or a growing table shows up in the log next to its test.
 */
static void probe(const char *tag)
{
	char path[300];
	char buf[256];
	char named[256];
	int counts[5] = { 0, 0, 0, 0, 0 }; /* R S Z T other */
	long memfree = -1;
	struct dirent *de;
	DIR *d;
	FILE *f;

	named[0] = '\0';
	d = opendir("/proc");
	if (!d)
		return;
	while ((de = readdir(d)) != NULL)
	{
		char *rp;
		char state;
		int fd;
		ssize_t n;

		if (de->d_name[0] < '1' || de->d_name[0] > '9')
			continue;
		snprintf(path, sizeof(path), "/proc/%s/stat", de->d_name);
		fd = open(path, O_RDONLY);
		if (fd < 0)
			continue;
		n = read(fd, buf, sizeof(buf) - 1);
		close(fd);
		if (n <= 0)
			continue;
		buf[n] = '\0';
		rp = strrchr(buf, ')');
		state = (rp && rp[1] == ' ') ? rp[2] : '?';
		switch (state)
		{
		case 'R': counts[0]++; break;
		case 'S': case 'D': counts[1]++; break;
		case 'Z': counts[2]++; break;
		case 'T': case 't': counts[3]++; break;
		default: counts[4]++; break;
		}
		if (state != 'S' && strcmp(de->d_name, "1") != 0 &&
		    strlen(named) + strlen(buf) / 4 + 2 < sizeof(named))
		{
			char *lp = strchr(buf, '(');

			if (rp)
				rp[1] = '\0';
			strncat(named, " ", sizeof(named) - strlen(named) - 1);
			strncat(named, de->d_name, sizeof(named) - strlen(named) - 1);
			strncat(named, lp ? lp : "", sizeof(named) - strlen(named) - 1);
			named[sizeof(named) - 1] = '\0';
			buf[0] = state;
			buf[1] = '\0';
			strncat(named, buf, sizeof(named) - strlen(named) - 1);
		}
	}
	closedir(d);
	f = fopen("/proc/meminfo", "r");
	if (f)
	{
		while (fgets(buf, sizeof(buf), f))
			if (sscanf(buf, "MemFree: %ld", &memfree) == 1)
				break;
		fclose(f);
	}
	emit("LTP_PROBE %s R=%d S=%d Z=%d T=%d X=%d memfree=%ld%s", tag,
	     counts[0], counts[1], counts[2], counts[3], counts[4], memfree,
	     named);
}

static int split(char *line, char **argv)
{
	int argc = 0;
	char *tok;

	for (tok = strtok(line, " \t\r\n"); tok && argc < MAX_ARGS;
	     tok = strtok(NULL, " \t\r\n"))
		argv[argc++] = tok;
	argv[argc] = NULL;
	return argc;
}

static void mkdir_p(char *path)
{
	char *p;

	for (p = path + 1; *p; p++)
	{
		if (*p != '/')
			continue;
		*p = '\0';
		mkdir(path, 0755);
		*p = '/';
	}
}

/*
 * The root may be MINIX (14-character names) but LTP helpers and the kernel
 * config have longer names: /ltp/aliases holds "SRC DEST" lines and each SRC
 * is copied to DEST on the tmpfs (or any writable path) before the first test.
 */
static void install_aliases(void)
{
	char line[MAX_LINE];
	FILE *list = fopen(ALIASES, "r");

	if (!list)
		return;
	while (fgets(line, sizeof(line), list))
	{
		char *argv[MAX_ARGS + 1];
		char buf[4096];
		ssize_t n;
		int in, out;

		if (split(line, argv) != 2 || argv[0][0] == '#')
			continue;
		mkdir_p(argv[1]);
		in = open(argv[0], O_RDONLY);
		out = open(argv[1], O_WRONLY | O_CREAT | O_TRUNC, 0755);
		if (in < 0 || out < 0)
		{
			emit("LTP_WARN alias %s -> %s errno=%d", argv[0], argv[1],
			     errno);
		}
		else
		{
			while ((n = read(in, buf, sizeof(buf))) > 0)
				if (write(out, buf, n) != n)
					break;
		}
		if (in >= 0)
			close(in);
		if (out >= 0)
			close(out);
	}
	fclose(list);
}

int main(void)
{
	char line[MAX_LINE];
	char *argv[MAX_ARGS + 1];
	long timeout_ms = 120000;
	int total = 0;
	FILE *list;

	if (fcntl(STDOUT_FILENO, F_GETFD) < 0)
	{
		int fd = open("/dev/console", O_RDWR);

		if (fd >= 0)
		{
			dup2(fd, STDIN_FILENO);
			dup2(fd, STDOUT_FILENO);
			dup2(fd, STDERR_FILENO);
		}
	}
	/*
	 * /tmp is a tmpfs, as on the images LTP normally runs on: the root may
	 * be MINIX (14-character names) and LTP names its files longer. The
	 * size and inode limits are tmpfs defaults (half of RAM).
	 */
	mkdir("/tmp", 01777);
	if (mount("tmpfs", "/tmp", "tmpfs", MS_NOSUID | MS_NODEV, NULL) != 0)
		emit("LTP_WARN mount tmpfs /tmp errno=%d", errno);
	chmod("/tmp", 01777);
	if (chdir("/tmp") != 0)
		emit("LTP_WARN chdir /tmp errno=%d", errno);

	mkdir("/boot", 0755);
	if (mount("tmpfs", "/boot", "tmpfs", MS_NOSUID | MS_NODEV, NULL) != 0)
		emit("LTP_WARN mount tmpfs /boot errno=%d", errno);
	install_aliases();
	list = fopen(RUNLIST, "r");
	if (!list)
	{
		emit("LTP_RUN_ERROR open %s errno=%d", RUNLIST, errno);
		emit("LTP_RUN_DONE total=0");
		for (;;)
			sleep(3600);
	}
	while (fgets(line, sizeof(line), list))
	{
		int argc;
		char *path;

		argc = split(line, argv);
		if (argc == 0 || argv[0][0] == '#')
			continue;
		if (strcmp(argv[0], "@timeout") == 0)
		{
			if (argc > 1 && atol(argv[1]) > 0)
				timeout_ms = atol(argv[1]) * 1000L;
			continue;
		}
		if (argc < 3)
			continue;
		path = argv[1];
		run_one(argv[0], path, &argv[2], timeout_ms);
		probe(argv[0]);
		total++;
	}
	fclose(list);
	sync();
	emit("LTP_RUN_DONE total=%d", total);
	for (;;)
		sleep(3600);
}
