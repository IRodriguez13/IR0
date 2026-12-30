/**
 * IR0 Kernel — Core system software
 * Copyright (C) 2026  Iván Rodriguez
 *
 * File: cases_proc.c
 * Description: Conformance cases for pipes, fork/exec/wait and signals.
 *              Expected results follow Linux (fs/pipe.c, kernel/fork.c,
 *              kernel/exit.c, fs/exec.c, kernel/signal.c) and signal(7).
 */

/* SPDX-License-Identifier: GPL-3.0-only */

#include "conf.h"

#include <sys/mman.h>

#include <poll.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <sys/utsname.h>
#include <time.h>

/* include/uapi/linux/sched.h */
#define CONF_CLONE_FILES 0x00000400UL
/* <asm-generic/signal-defs.h> */
#define CONF_SA_NOCLDWAIT 2UL
#define WAIT_MS 5000L
#define FAR_PID 0x3ffffff0L
/* Linux uapi/linux/sched.h: VM, FS, FILES, SIGHAND, THREAD. */
#define THREAD_FLAGS 0x00010f00UL
/* VM, VFORK. */
#define VFORK_FLAGS 0x00004100UL
/*
 * SIMD register v15 of the ISA, as wide as the kernel lets user code use
 * it: ymm15 with the AVX state enabled, else xmm15; q15 on arm64.
 */
#define SIMD_MAX 32
/* Linux x86-64 ucontext: uc_mcontext.fpregs, and in the image the xmm and
 * YMM-high areas and _fpx_sw_bytes.magic1. */
#define UC_FPREGS_OFF 224
#define FX_XMM_OFF 160
#define XS_YMMH_OFF 576
#define FX_SW_MAGIC_OFF 464

static volatile int g_hits;
static volatile int g_last_sig;
static volatile unsigned long g_mask_in_handler;

static void on_signal(int sig)
{
	g_hits++;
	g_last_sig = sig;
}

static void on_signal_mask(int sig)
{
	unsigned long cur = 0;

	(void)S4(SYS_rt_sigprocmask, SIG_BLOCK, 0, &cur, sizeof(cur));
	g_mask_in_handler = cur;
	on_signal(sig);
}

/* Fork a child that exits with code; return its pid. */
static long spawn_exit(int code)
{
	long pid = rt_fork();

	if (pid == 0)
		rt_exit(code);
	return pid;
}

int pipe_roundtrip(void)
{
	char buf[16];
	int p[2];
	long r;

	OK(r, S2(SYS_pipe2, p, 0));
	EXPECT(r, 0);
	CHECK(p[0] >= 0 && p[1] >= 0 && p[0] != p[1]);
	EXPECT(S3(SYS_write, p[1], "pipe!", 5), 5);
	EXPECT(S3(SYS_read, p[0], buf, sizeof(buf)), 5);
	CHECK(rt_memeq(buf, "pipe!", 5));
	EXPECT_ERR(S3(SYS_write, p[0], "x", 1), EBADF);
	EXPECT_ERR(S3(SYS_read, p[1], buf, 1), EBADF);
	return CONF_PASS;
}

int pipe_eof_after_writer_close(void)
{
	char buf[4];
	int p[2];
	long r;

	OK(r, S2(SYS_pipe2, p, 0));
	EXPECT(S3(SYS_write, p[1], "ab", 2), 2);
	EXPECT(S1(SYS_close, p[1]), 0);
	EXPECT(S3(SYS_read, p[0], buf, sizeof(buf)), 2);
	EXPECT(S3(SYS_read, p[0], buf, sizeof(buf)), 0);
	return CONF_PASS;
}

int pipe_epipe_when_ignored(void)
{
	int p[2];
	long r;

	OK(r, rt_sigaction(SIGPIPE, SIG_IGN, 0, 0));
	OK(r, S2(SYS_pipe2, p, 0));
	EXPECT(S1(SYS_close, p[0]), 0);
	EXPECT_ERR(S3(SYS_write, p[1], "x", 1), EPIPE);
	return CONF_PASS;
}

int pipe_sigpipe_kills_writer(void)
{
	int status = 0;
	int p[2];
	long r;
	long pid;

	OK(r, S2(SYS_pipe2, p, 0));
	EXPECT(S1(SYS_close, p[0]), 0);
	OK(pid, rt_fork());
	if (pid == 0)
	{
		(void)S3(SYS_write, p[1], "x", 1);
		rt_exit(0);
	}
	EXPECT(conf_child_status(pid, &status, WAIT_MS), pid);
	CHECK(RT_SIGNALED(status));
	EXPECT(RT_TERMSIG(status), SIGPIPE);
	return CONF_PASS;
}

int pipe_nonblock_eagain(void)
{
	char buf[4];
	int p[2];
	long r;
	long fl;

	OK(r, S2(SYS_pipe2, p, O_NONBLOCK | O_CLOEXEC));
	EXPECT_ERR(S3(SYS_read, p[0], buf, sizeof(buf)), EAGAIN);
	OK(fl, S2(SYS_fcntl, p[0], F_GETFL));
	CHECK(fl & O_NONBLOCK);
	EXPECT(S2(SYS_fcntl, p[1], F_GETFD), FD_CLOEXEC);
	EXPECT_ERR(S2(SYS_pipe2, p, 0x7fff0000), EINVAL);
	EXPECT_ERR(S2(SYS_pipe2, 0, 0), EFAULT);
	return CONF_PASS;
}

int pipe_capacity_then_eagain(void)
{
	static char chunk[1024];
	long total = 0;
	long w = 0;
	int p[2];
	long r;
	int i;

	OK(r, S2(SYS_pipe2, p, O_NONBLOCK));
	for (i = 0; i < 1024; i++)
	{
		w = S3(SYS_write, p[1], chunk, sizeof(chunk));
		if (w < 0)
			break;
		total += w;
	}
	EXPECT(w, -EAGAIN);
	CHECK(total >= 4096);
	rt_diag("pipe_capacity", total);
	return CONF_PASS;
}

/* A writev(2) is one write: one packet, and all or nothing to PIPE_BUF. */
int pipe_writev_is_one_write(void)
{
	static char fill[4096];
	struct iovec iov[2];
	char buf[8];
	int p[2];

	iov[0].iov_base = "abc";
	iov[0].iov_len = 3;
	iov[1].iov_base = "def";
	iov[1].iov_len = 3;
	EXPECT(S2(SYS_pipe2, p, O_DIRECT | O_NONBLOCK), 0);
	EXPECT(S3(SYS_writev, p[1], iov, 2), 6);
	EXPECT(S3(SYS_read, p[0], buf, sizeof(buf)), 6);
	CHECK(rt_memeq(buf, "abcdef", 6));

	/* Room for the first buffer, not for both. */
	EXPECT(S2(SYS_pipe2, p, O_NONBLOCK), 0);
	EXPECT(S3(SYS_fcntl, p[1], F_SETPIPE_SZ, 4096), 4096);
	EXPECT(S3(SYS_write, p[1], fill, 4092), 4092);
	EXPECT_ERR(S3(SYS_writev, p[1], iov, 2), EAGAIN);
	EXPECT(S3(SYS_read, p[0], fill, sizeof(fill)), 4092);
	return CONF_PASS;
}

int proc_fork_exit_status(void)
{
	int status = 0;
	long pid;

	OK(pid, spawn_exit(42));
	CHECK(pid > 0);
	EXPECT(conf_child_status(pid, &status, WAIT_MS), pid);
	CHECK(RT_EXITED(status));
	EXPECT(RT_EXITCODE(status), 42);
	OK(pid, spawn_exit(256 + 3));
	EXPECT(conf_child_status(pid, &status, WAIT_MS), pid);
	EXPECT(RT_EXITCODE(status), 3);
	return CONF_PASS;
}

/*
 * fork, _exit and wait a thousand times in a row: every child is reaped
 * once with its own status. Under QEMU_SMP the other CPUs take the big
 * lock on every tick while this loop runs through the kernel.
 */
int proc_fork_exit_wait_loop(void)
{
	int status;
	long pid;
	int i;

	for (i = 0; i < 1000; i++)
	{
		status = 0;
		OK(pid, spawn_exit(i & 0x7f));
		CHECK(pid > 0);
		EXPECT(conf_child_status(pid, &status, WAIT_MS), pid);
		CHECK(RT_EXITED(status));
		EXPECT(RT_EXITCODE(status), i & 0x7f);
	}
	EXPECT_ERR(rt_wait(-1, &status, 0), ECHILD);
	return CONF_PASS;
}

int proc_wait_echild(void)
{
	int status;

	EXPECT_ERR(rt_wait(-1, &status, 0), ECHILD);
	EXPECT_ERR(rt_wait(FAR_PID, &status, 0), ECHILD);
	EXPECT_ERR(rt_wait(-1, &status, 0x7fff0000), EINVAL);
	return CONF_PASS;
}

int proc_wait_wnohang(void)
{
	int status = 0;
	long pid;

	OK(pid, rt_fork());
	if (pid == 0)
	{
		rt_sleep_ms(200);
		rt_exit(5);
	}
	EXPECT(rt_wait(pid, &status, WNOHANG), 0);
	EXPECT(conf_child_status(pid, &status, WAIT_MS), pid);
	EXPECT(RT_EXITCODE(status), 5);
	return CONF_PASS;
}

int proc_wait_specific_pid(void)
{
	int status = 0;
	long a;
	long b;

	OK(a, spawn_exit(11));
	OK(b, spawn_exit(22));
	EXPECT(conf_child_status(b, &status, WAIT_MS), b);
	EXPECT(RT_EXITCODE(status), 22);
	EXPECT(conf_child_status(a, &status, WAIT_MS), a);
	EXPECT(RT_EXITCODE(status), 11);
	EXPECT_ERR(rt_wait(a, &status, WNOHANG), ECHILD);
	return CONF_PASS;
}

int proc_wait_null_status(void)
{
	long pid;

	OK(pid, spawn_exit(0));
	rt_sleep_ms(50);
	EXPECT(rt_wait(pid, 0, 0), pid);
	return CONF_PASS;
}

int proc_ids(void)
{
	int status = 0;
	long me;
	long pid;

	OK(me, S0(SYS_getpid));
	EXPECT(S0(SYS_gettid), me);
	OK(pid, rt_fork());
	if (pid == 0)
		rt_exit(S0(SYS_getppid) == me ? 0 : 1);
	EXPECT(conf_child_status(pid, &status, WAIT_MS), pid);
	EXPECT(status, 0);
	return CONF_PASS;
}

int proc_setsid(void)
{
	int status = 0;
	long pid;

	OK(pid, rt_fork());
	if (pid == 0)
	{
		long me = S0(SYS_getpid);

		if (S0(SYS_setsid) != me)
			rt_exit(1);
		if (S1(SYS_getpgid, 0) != me || S1(SYS_getsid, 0) != me)
			rt_exit(2);
		/* A session leader cannot create another session. */
		rt_exit(S0(SYS_setsid) == -EPERM ? 0 : 3);
	}
	EXPECT(conf_child_status(pid, &status, WAIT_MS), pid);
	EXPECT(RT_EXITCODE(status), 0);
	return CONF_PASS;
}

int proc_uname(void)
{
	struct utsname u;

	EXPECT(S1(SYS_uname, &u), 0);
	CHECK(u.sysname[0] != '\0' && u.release[0] != '\0');
	CHECK(rt_streq(u.machine, RT_MACHINE));
	EXPECT_ERR(S1(SYS_uname, 0), EFAULT);
	return CONF_PASS;
}

int proc_exec_errors(void)
{
	char *argv[2];
	long fd;

	argv[0] = (char *)"x";
	argv[1] = 0;
	EXPECT_ERR(S3(SYS_execve, "/nonexistent/prog", argv, 0), ENOENT);
	OK(fd, conf_creat("noexec", "#!/bin/sh\n"));
	EXPECT(S1(SYS_close, fd), 0);
	EXPECT_ERR(S3(SYS_execve, "noexec", argv, 0), EACCES);
	EXPECT_ERR(S3(SYS_execve, ".", argv, 0), EACCES);
	EXPECT_ERR(S3(SYS_execve, 0, argv, 0), EFAULT);
	return CONF_PASS;
}

/*
 * A regular file used as a directory is ENOTDIR for execve as for any
 * lookup (Linux do_open_execat() -> path walk), relative or absolute,
 * whatever the caller's group (LTP execve03 runs with setgid(nobody)).
 */
static int exec_enotdir_here(void)
{
	char path[256];
	char *argv[2];
	long fd;

	argv[0] = (char *)"x";
	argv[1] = 0;
	OK(fd, S4(SYS_openat, AT_FDCWD, "fake", O_CREAT | O_WRONLY, 0444));
	EXPECT(S1(SYS_close, fd), 0);
	EXPECT_ERR(S3(SYS_execve, "fake/fake", argv, 0), ENOTDIR);
	CHECK(S2(SYS_getcwd, path, sizeof(path) - 16) > 0);
	rt_cat(path, sizeof(path), "/fake/fake");
	EXPECT_ERR(S3(SYS_execve, path, argv, 0), ENOTDIR);
	return CONF_PASS;
}

int proc_exec_enotdir(void)
{
	char dir[256];
	int ret;

	(void)S1(SYS_umask, 0);
	EXPECT(S1(SYS_setgid, 65534), 0);
	if (exec_enotdir_here() != CONF_PASS)
		return CONF_FAIL;
	/* The LTP tmpdir: a tmpfs, entered by its absolute path. */
	CHECK(S2(SYS_getcwd, dir, sizeof(dir) - 8) > 0);
	rt_cat(dir, sizeof(dir), "/t");
	EXPECT(S3(SYS_mkdirat, AT_FDCWD, dir, 0777), 0);
	EXPECT(S5(SYS_mount, "tmpfs", dir, "tmpfs", 0, 0), 0);
	EXPECT(S1(SYS_chdir, dir), 0);
	ret = exec_enotdir_here();
	EXPECT(S1(SYS_chdir, ".."), 0);
	EXPECT(S2(SYS_umount2, dir, 0), 0);
	return ret;
}

static long exec_probe_signal(const char *mode, long arg, const char *extra,
			      int sig)
{
	char num[24];
	char *argv[6];
	int status = 0;
	long pid;
	long ret;

	num[0] = '\0';
	rt_catn(num, sizeof(num), arg);
	argv[0] = (char *)conf_self;
	argv[1] = (char *)"--probe";
	argv[2] = (char *)mode;
	argv[3] = num;
	argv[4] = (char *)extra;
	argv[5] = 0;
	pid = rt_fork();
	if (pid < 0)
		return pid;
	if (pid == 0)
	{
		if (sig)
			S2(SYS_kill, S0(SYS_getpid), sig);
		ret = S3(SYS_execve, conf_self, argv, 0);
		rt_exit(ret == -ENOSYS ? 120 : 121);
	}
	ret = conf_child_status(pid, &status, WAIT_MS);
	if (ret < 0)
		return ret;
	if (!RT_EXITED(status))
		return -1000 - RT_TERMSIG(status);
	return RT_EXITCODE(status);
}

static long exec_probe(const char *mode, long arg, const char *extra)
{
	return exec_probe_signal(mode, arg, extra, 0);
}

/*
 * execve(2): an ignored signal stays ignored (nohup(1)), a caught one is back
 * to its default, the mask and the pending signals are kept.
 */
int proc_exec_keeps_signals(void)
{
	unsigned long set = 1UL << (SIGTERM - 1);
	long r;

	OK(r, rt_sigaction(SIGUSR1, SIG_IGN, 0, 0));
	OK(r, rt_sigaction(SIGUSR2, on_signal, SA_RESTART, 0));
	EXPECT(S4(SYS_rt_sigprocmask, SIG_SETMASK, &set, 0, 8), 0);
	EXPECT(exec_probe_signal("signals", 0, 0, SIGTERM), 0);
	return CONF_PASS;
}

/* execve(2) on Linux: a NULL envp is an empty environment. */
int proc_exec_null_env(void)
{
	char *argv[] = { (char *)conf_self, (char *)"--probe",
			 (char *)"noenv", (char *)"1", 0 };
	char *envp[] = { (char *)"KEPT=no", 0 };
	int status = 0;
	long pid;

	OK(pid, rt_fork());
	if (pid == 0)
	{
		S3(SYS_execve, conf_self, argv, envp);
		rt_exit(121);
	}
	EXPECT(conf_child_status(pid, &status, WAIT_MS), pid);
	EXPECT(status, 0);
	return CONF_PASS;
}

/*
 * The command name is the last component of the name execve(2) ran, not of
 * argv[0]; AT_EXECFN is that name whole, and /proc/self/exe the file.
 */
int proc_exec_names(void)
{
	char *argv[] = { (char *)"other/zero", (char *)"--probe",
			 (char *)"names", (char *)"0", (char *)"./alias", 0 };
	int status = 0;
	long pid;

	EXPECT(S5(SYS_linkat, AT_FDCWD, conf_self, AT_FDCWD, "target", 0), 0);
	EXPECT(S3(SYS_symlinkat, "target", AT_FDCWD, "alias"), 0);
	OK(pid, rt_fork());
	if (pid == 0)
	{
		S3(SYS_execve, "./alias", argv, 0);
		rt_exit(121);
	}
	EXPECT(conf_child_status(pid, &status, WAIT_MS), pid);
	EXPECT(status, 0);
	EXPECT(S3(SYS_unlinkat, AT_FDCWD, "target", 0), 0);
	return CONF_PASS;
}

/*
 * Interval timers are not inherited by fork but survive execve (setitimer(2),
 * alarm(2)): the image a child execs still has the alarm it armed.
 */
int proc_exec_keeps_itimer(void)
{
	struct itimerval it = { { 0, 0 }, { 5, 0 } };
	char *argv[5];
	int status = 0;
	long pid;
	long ret;

	argv[0] = (char *)conf_self;
	argv[1] = (char *)"--probe";
	argv[2] = (char *)"itimer";
	argv[3] = (char *)"5";
	argv[4] = 0;
	pid = rt_fork();
	CHECK(pid >= 0);
	if (pid == 0)
	{
		if (S3(SYS_setitimer, ITIMER_REAL, &it, 0) != 0)
			rt_exit(122);
		ret = S3(SYS_execve, conf_self, argv, 0);
		rt_exit(ret == -ENOSYS ? 120 : 121);
	}
	EXPECT(conf_child_status(pid, &status, WAIT_MS), pid);
	rt_diag("probe_status", RT_EXITED(status) ? RT_EXITCODE(status) : -1);
	CHECK(RT_EXITED(status) && RT_EXITCODE(status) == 0);
	return CONF_PASS;
}

/*
 * /proc/self/exe is the whole name execve() ran, and /proc/self/cwd and
 * /proc/self/root are the task's cwd and root (Linux proc_exe_link(),
 * proc_cwd_link(), proc_root_link()), however deep: this image runs
 * again from the bottom of 128 nested directories and checks them.
 */
int proc_deep_exe_cwd_links(void)
{
	static char path[4096];
	struct stat st;
	char *argv[6];
	int status = 0;
	long pid;
	long ret;
	int i;

	if (S4(SYS_newfstatat, AT_FDCWD, "/proc/self", &st, 0) != 0)
	{
		(void)S3(SYS_mkdirat, AT_FDCWD, "/proc", 0555);
		(void)S5(SYS_mount, "proc", "/proc", "proc", 0, 0);
	}
	for (i = 0; i < 128; i++)
	{
		EXPECT(S3(SYS_mkdirat, AT_FDCWD, "deep_level_", 0755), 0);
		EXPECT(S1(SYS_chdir, "deep_level_"), 0);
	}
	CHECK(S2(SYS_getcwd, path, sizeof(path) - 8) > 0);
	rt_cat(path, sizeof(path), "/c");
	EXPECT(S5(SYS_linkat, AT_FDCWD, conf_self, AT_FDCWD, "c", 0), 0);
	argv[0] = path;
	argv[1] = (char *)"--probe";
	argv[2] = (char *)"links";
	argv[3] = (char *)"0";
	argv[4] = path;
	argv[5] = 0;
	pid = rt_fork();
	CHECK(pid >= 0);
	if (pid == 0)
	{
		ret = S3(SYS_execve, path, argv, 0);
		rt_exit(ret == -ENAMETOOLONG ? 122 : 121);
	}
	ret = conf_child_status(pid, &status, WAIT_MS);
	EXPECT(ret, pid);
	CHECK(RT_EXITED(status));
	EXPECT((long)RT_EXITCODE(status), 0);
	EXPECT(S3(SYS_unlinkat, AT_FDCWD, "c", 0), 0);
	return CONF_PASS;
}


/*
 * A running program is not opened to write nor truncated, and a file that
 * is open to write does not run (Linux deny_write_access()).
 */
int proc_exec_text_busy(void)
{
	char *argv[] = { (char *)"w", 0 };
	long fd;
	long size;

	OK(fd, S4(SYS_openat, AT_FDCWD, conf_self, O_RDONLY, 0));
	OK(size, S3(SYS_lseek, fd, 0, SEEK_END));
	S1(SYS_close, fd);
	EXPECT_ERR(S4(SYS_openat, AT_FDCWD, conf_self, O_WRONLY, 0), ETXTBSY);
	EXPECT_ERR(S4(SYS_openat, AT_FDCWD, conf_self, O_RDWR, 0), ETXTBSY);
	EXPECT_ERR(S2(SYS_truncate, conf_self, size), ETXTBSY);

	OK(fd, S4(SYS_openat, AT_FDCWD, "w", O_CREAT | O_WRONLY, 0755));
	EXPECT_ERR(S3(SYS_execve, "w", argv, 0), ETXTBSY);
	S1(SYS_close, fd);
	EXPECT_ERR(S3(SYS_execve, "w", argv, 0), ENOEXEC);
	OK(fd, S4(SYS_openat, AT_FDCWD, "w", O_WRONLY, 0));
	S1(SYS_close, fd);
	return CONF_PASS;
}

int proc_exec_exit_status(void)
{
	long r = exec_probe("exit", 7, 0);

	if (r == 120)
		return CONF_TCONF;
	EXPECT(r, 7);
	EXPECT(exec_probe("argv", 0, "last"), 0);
	return CONF_PASS;
}

int proc_exec_cloexec(void)
{
	long keep;
	long drop;

	OK(keep, conf_creat("keep", 0));
	OK(drop, S4(SYS_openat, AT_FDCWD, "drop", O_CREAT | O_RDWR | O_CLOEXEC,
		    0644));
	EXPECT(exec_probe("fdopen", keep, 0), 0);
	EXPECT(exec_probe("fdclosed", drop, 0), 0);
	return CONF_PASS;
}

int proc_fork_fd_inherit(void)
{
	char buf[8];
	int status = 0;
	int p[2];
	long pid;
	long r;

	OK(r, S2(SYS_pipe2, p, 0));
	OK(pid, rt_fork());
	if (pid == 0)
		rt_exit(S3(SYS_write, p[1], "kid", 3) == 3 ? 0 : 1);
	EXPECT(conf_child_status(pid, &status, WAIT_MS), pid);
	EXPECT(status, 0);
	EXPECT(S3(SYS_read, p[0], buf, sizeof(buf)), 3);
	CHECK(rt_memeq(buf, "kid", 3));
	return CONF_PASS;
}

int sig_handler_runs(void)
{
	long r;

	OK(r, rt_sigaction(SIGUSR1, on_signal, 0, 0));
	EXPECT(S2(SYS_kill, S0(SYS_getpid), SIGUSR1), 0);
	EXPECT(g_hits, 1);
	EXPECT(g_last_sig, SIGUSR1);
	EXPECT(S2(SYS_kill, S0(SYS_getpid), 0), 0);
	EXPECT(g_hits, 1);
	return CONF_PASS;
}

int sig_old_action(void)
{
	struct ksigaction old;
	long r;

	OK(r, rt_sigaction(SIGUSR2, on_signal, SA_RESTART, 0));
	rt_fill(&old, 0, sizeof(old));
	OK(r, rt_sigaction(SIGUSR2, SIG_IGN, 0, &old));
	CHECK(old.handler == on_signal);
	CHECK(old.flags & SA_RESTART);
	EXPECT(S4(SYS_rt_sigaction, SIGUSR2, 0, &old, 8), 0);
	CHECK(old.handler == SIG_IGN);
	EXPECT_ERR(S4(SYS_rt_sigaction, SIGUSR2, 0, &old, 4), EINVAL);
	return CONF_PASS;
}

int sig_block_pending(void)
{
	unsigned long set = SIGBIT(SIGUSR1);
	unsigned long pending = 0;
	long r;

	OK(r, rt_sigaction(SIGUSR1, on_signal, 0, 0));
	EXPECT(S4(SYS_rt_sigprocmask, SIG_BLOCK, &set, 0, 8), 0);
	EXPECT(S2(SYS_kill, S0(SYS_getpid), SIGUSR1), 0);
	EXPECT(S2(SYS_kill, S0(SYS_getpid), SIGUSR1), 0);
	EXPECT(g_hits, 0);
	EXPECT(S2(SYS_rt_sigpending, &pending, 8), 0);
	CHECK(pending & SIGBIT(SIGUSR1));
	EXPECT(S4(SYS_rt_sigprocmask, SIG_UNBLOCK, &set, 0, 8), 0);
	/* Standard signals do not queue: two sends, one delivery. */
	EXPECT(g_hits, 1);
	EXPECT(S2(SYS_rt_sigpending, &pending, 8), 0);
	CHECK(!(pending & SIGBIT(SIGUSR1)));
	EXPECT_ERR(S4(SYS_rt_sigprocmask, 99, &set, 0, 8), EINVAL);
	return CONF_PASS;
}

int sig_kill_stop_uncatchable(void)
{
	unsigned long set = SIGBIT(SIGKILL) | SIGBIT(SIGSTOP);
	unsigned long cur = 0;

	EXPECT_ERR(rt_sigaction(SIGKILL, on_signal, 0, 0), EINVAL);
	EXPECT_ERR(rt_sigaction(SIGSTOP, SIG_IGN, 0, 0), EINVAL);
	/* Blocking them is silently ignored. */
	EXPECT(S4(SYS_rt_sigprocmask, SIG_BLOCK, &set, 0, 8), 0);
	EXPECT(S4(SYS_rt_sigprocmask, SIG_BLOCK, 0, &cur, 8), 0);
	EXPECT(cur & set, 0);
	return CONF_PASS;
}

/* prepare_signal(): SIGCONT drops the pending stop signals, and they it. */
int sig_cont_and_stop_cancel(void)
{
	unsigned long set = SIGBIT(SIGTSTP) | SIGBIT(SIGTTIN) | SIGBIT(SIGCONT);
	unsigned long pending = 0;
	long self = S0(SYS_getpid);

	EXPECT(S4(SYS_rt_sigprocmask, SIG_BLOCK, &set, 0, 8), 0);
	EXPECT(S2(SYS_kill, self, SIGTSTP), 0);
	EXPECT(S2(SYS_kill, self, SIGTTIN), 0);
	EXPECT(S2(SYS_kill, self, SIGCONT), 0);
	EXPECT(S2(SYS_rt_sigpending, &pending, 8), 0);
	EXPECT(pending & set, SIGBIT(SIGCONT));
	EXPECT(S2(SYS_kill, self, SIGTSTP), 0);
	EXPECT(S2(SYS_rt_sigpending, &pending, 8), 0);
	EXPECT(pending & set, SIGBIT(SIGTSTP));
	EXPECT(S2(SYS_kill, self, SIGCONT), 0);
	EXPECT(S4(SYS_rt_sigprocmask, SIG_UNBLOCK, &set, 0, 8), 0);
	return CONF_PASS;
}

static int g_order[2];
static volatile int g_order_n;

static void on_ordered_signal(int sig)
{
	if (g_order_n < 2)
		g_order[g_order_n] = sig;
	g_order_n++;
}

/*
 * Signals that become deliverable together all get their frame before user
 * code runs: lowest number first, so the last one's handler runs first.
 */
int sig_handlers_nest(void)
{
	unsigned long set = SIGBIT(SIGUSR1) | SIGBIT(SIGUSR2);
	long r;

	OK(r, rt_sigaction(SIGUSR1, on_ordered_signal, 0, 0));
	OK(r, rt_sigaction(SIGUSR2, on_ordered_signal, 0, 0));
	EXPECT(S4(SYS_rt_sigprocmask, SIG_BLOCK, &set, 0, 8), 0);
	EXPECT(S2(SYS_kill, S0(SYS_getpid), SIGUSR1), 0);
	EXPECT(S2(SYS_kill, S0(SYS_getpid), SIGUSR2), 0);
	EXPECT(S4(SYS_rt_sigprocmask, SIG_UNBLOCK, &set, 0, 8), 0);
	EXPECT(g_order_n, 2);
	EXPECT(g_order[0], SIGUSR2);
	EXPECT(g_order[1], SIGUSR1);
	return CONF_PASS;
}

int sig_invalid_signum(void)
{
	EXPECT_ERR(rt_sigaction(0, on_signal, 0, 0), EINVAL);
	EXPECT_ERR(rt_sigaction(65, on_signal, 0, 0), EINVAL);
	EXPECT_ERR(S2(SYS_kill, S0(SYS_getpid), 65), EINVAL);
	EXPECT_ERR(S2(SYS_kill, S0(SYS_getpid), -1), EINVAL);
	return CONF_PASS;
}

int sig_kill_esrch(void)
{
	EXPECT_ERR(S2(SYS_kill, FAR_PID, SIGUSR1), ESRCH);
	EXPECT_ERR(S2(SYS_kill, FAR_PID, 0), ESRCH);
	return CONF_PASS;
}

int sig_ignored_is_discarded(void)
{
	unsigned long pending = 0;
	long r;

	OK(r, rt_sigaction(SIGUSR1, SIG_IGN, 0, 0));
	EXPECT(S2(SYS_kill, S0(SYS_getpid), SIGUSR1), 0);
	EXPECT(S2(SYS_rt_sigpending, &pending, 8), 0);
	EXPECT(pending & SIGBIT(SIGUSR1), 0);
	return CONF_PASS;
}

int sig_default_terminates(void)
{
	int status = 0;
	long pid;

	OK(pid, rt_fork());
	if (pid == 0)
	{
		(void)S2(SYS_kill, S0(SYS_getpid), SIGUSR1);
		rt_exit(0);
	}
	EXPECT(conf_child_status(pid, &status, WAIT_MS), pid);
	CHECK(RT_SIGNALED(status));
	EXPECT(RT_TERMSIG(status), SIGUSR1);
	return CONF_PASS;
}

int sig_kill_child_sigterm(void)
{
	int status = 0;
	long pid;

	OK(pid, rt_fork());
	if (pid == 0)
	{
		for (;;)
			rt_sleep_ms(1000);
	}
	rt_sleep_ms(20);
	EXPECT(S2(SYS_kill, pid, SIGTERM), 0);
	EXPECT(conf_child_status(pid, &status, WAIT_MS), pid);
	CHECK(RT_SIGNALED(status));
	EXPECT(RT_TERMSIG(status), SIGTERM);
	return CONF_PASS;
}

static long slab_kb(void)
{
	static char buf[2048];
	const char *key = "Slab:";
	long fd = S4(SYS_openat, AT_FDCWD, "/proc/meminfo", O_RDONLY, 0);
	long n;
	long i;
	long k;

	if (fd < 0)
		return fd;
	n = S3(SYS_read, fd, buf, sizeof(buf) - 1);
	S1(SYS_close, fd);
	for (i = 0; i < n; i++)
	{
		for (k = 0; key[k] && i + k < n && buf[i + k] == key[k]; k++)
			;
		if (key[k])
			continue;
		for (i += k; i < n && buf[i] == ' '; i++)
			;
		buf[n] = 0;
		return rt_atol(&buf[i]);
	}
	return -1;
}

/*
 * A task killed in the middle of a syscall leaves it by itself and gives
 * back what the kernel allocated for it: here the pollfd copy of ppoll(2),
 * 8 KiB a time.
 */
#define KILL_ROUNDS 128
#define KILL_NFDS 1024

int sig_kill_sleeper_frees_buffers(void)
{
	static struct pollfd fds[KILL_NFDS];
	long before;
	long after;
	long pid;
	int status = 0;
	int i;

	for (i = 0; i < KILL_NFDS; i++)
		fds[i].fd = -1;
	OK(before, slab_kb());
	for (i = 0; i < KILL_ROUNDS; i++)
	{
		OK(pid, rt_fork());
		if (pid == 0)
		{
			S5(SYS_ppoll, fds, KILL_NFDS, 0, 0, 8);
			rt_exit(9);
		}
		rt_sleep_ms(2);
		EXPECT(S2(SYS_kill, pid, SIGKILL), 0);
		EXPECT(conf_child_status(pid, &status, WAIT_MS), pid);
		CHECK(RT_SIGNALED(status) && RT_TERMSIG(status) == SIGKILL);
	}
	OK(after, slab_kb());
	rt_diag("slab_before_kb=", before);
	rt_diag("slab_after_kb=", after);
	/* All of it leaked would be 1 MiB. */
	CHECK(after - before < 256);
	return CONF_PASS;
}


static int exit_group_seven(void *arg)
{
	(void)arg;
	rt_sleep_ms(30);
	S1(SYS_exit_group, 7);
	return 0;
}

/*
 * The leader leaves with exit(2) while another thread lives on; the status
 * wait(2) reports is the group's, from the exit_group(2) that ends it.
 */
int sig_exit_group_after_leader(void)
{
	static char stack[8192] __attribute__((aligned(16)));
	int status = 0;
	long pid;

	OK(pid, rt_fork());
	if (pid == 0)
	{
		if (rt_clone_fn(THREAD_FLAGS, stack + sizeof(stack),
				exit_group_seven, 0) < 0)
			rt_exit(8);
		S1(SYS_exit, 3);
	}
	EXPECT(conf_child_status(pid, &status, WAIT_MS), pid);
	EXPECT(status, 7 << 8);
	return CONF_PASS;
}

/* What a thread of a thread-group case is given to do. */
struct group_job
{
	volatile int *ticks; /* shared page */
	volatile long child;
	long ticker;	     /* its thread id */
};

static struct group_job g_job;

static int tick_forever(void *arg)
{
	struct group_job *job = arg;

	for (;;)
	{
		__atomic_fetch_add(job->ticks, 1, __ATOMIC_RELAXED);
		rt_sleep_ms(1);
	}
	return 0;
}

static int exec_tgid_probe(void *arg)
{
	struct group_job *job = arg;
	char num[24];
	char tid[24];
	char *argv[6];

	num[0] = '\0';
	rt_catn(num, sizeof(num), S0(SYS_getpid));
	tid[0] = '\0';
	rt_catn(tid, sizeof(tid), job->ticker);
	argv[0] = (char *)conf_self;
	argv[1] = (char *)"--probe";
	argv[2] = (char *)"leader";
	argv[3] = num;
	argv[4] = tid;
	argv[5] = 0;
	(void)S3(SYS_execve, conf_self, argv, 0);
	S1(SYS_exit_group, 121);
	return 0;
}

/*
 * execve(2) ends every other thread and the caller becomes the leader: the
 * new image has the pid of the process as its pid and tid, and finds the
 * thread that counted in a shared page gone. @from_thread: a thread that is
 * not the leader calls it; the parent still waits for the same pid.
 */
static int exec_ends_threads(int from_thread)
{
	static char stacks[2][16384] __attribute__((aligned(16)));
	volatile int *ticks;
	int status = 0;
	int before;
	long pid;

	ticks = (volatile int *)S6(SYS_mmap, 0, 4096, PROT_READ | PROT_WRITE,
				   MAP_SHARED | MAP_ANONYMOUS | MAP_POPULATE, -1, 0);
	CHECK((long)ticks > 0);
	OK(pid, rt_fork());
	if (pid == 0)
	{
		g_job.ticks = ticks;
		g_job.ticker = rt_clone_fn(THREAD_FLAGS,
					   stacks[0] + sizeof(stacks[0]),
					   tick_forever, &g_job);
		if (g_job.ticker < 0)
			rt_exit(122);
		while (!*ticks)
			rt_sleep_ms(1);
		if (!from_thread)
			exec_tgid_probe(&g_job);
		if (rt_clone_fn(THREAD_FLAGS, stacks[1] + sizeof(stacks[1]),
				exec_tgid_probe, &g_job) < 0)
			rt_exit(122);
		for (;;)
			rt_sleep_ms(1000);
	}
	EXPECT(conf_child_status(pid, &status, WAIT_MS), pid);
	before = *ticks;
	rt_sleep_ms(50);
	EXPECT(*ticks, before);
	EXPECT(status, 0);
	return CONF_PASS;
}

int proc_exec_ends_other_threads(void)
{
	return exec_ends_threads(0);
}

int proc_exec_from_thread(void)
{
	return exec_ends_threads(1);
}

static int sleep_forever(void *arg)
{
	(void)arg;
	for (;;)
		rt_sleep_ms(1000);
	return 0;
}

/*
 * A stop holds every thread of the process, SIGCONT lets them all go on, and
 * the parent is told of each once. One thread makes calls and the other
 * sleeps in them, so both ways into the stop are used.
 */
static volatile int *g_beats;

static int beat_asleep(void *arg)
{
	(void)arg;
	for (;;)
	{
		__atomic_fetch_add(&g_beats[1], 1, __ATOMIC_ACQ_REL);
		rt_sleep_ms(1);
	}
	return 0;
}

static int both_beat(void)
{
	int a = __atomic_load_n(&g_beats[0], __ATOMIC_ACQUIRE);
	int b = __atomic_load_n(&g_beats[1], __ATOMIC_ACQUIRE);

	rt_sleep_ms(100);
	return (__atomic_load_n(&g_beats[0], __ATOMIC_ACQUIRE) != a) +
	       (__atomic_load_n(&g_beats[1], __ATOMIC_ACQUIRE) != b);
}

int sig_stop_holds_every_thread(void)
{
	static char stack[8192] __attribute__((aligned(16)));
	int status = 0;
	long page;
	long pid;
	int round;

	OK(page, S6(SYS_mmap, 0, 4096, PROT_READ | PROT_WRITE,
		    MAP_SHARED | MAP_ANONYMOUS, -1, 0));
	g_beats = (volatile int *)page;
	OK(pid, rt_fork());
	if (pid == 0)
	{
		if (rt_clone_fn(THREAD_FLAGS, stack + sizeof(stack),
				beat_asleep, 0) < 0)
			rt_exit(8);
		for (;;)
		{
			S0(SYS_getppid);
			__atomic_fetch_add(&g_beats[0], 1, __ATOMIC_ACQ_REL);
		}
	}
	for (round = 0; round < 3; round++)
	{
		EXPECT(both_beat(), 2);
		EXPECT(S2(SYS_kill, pid, SIGSTOP), 0);
		EXPECT(rt_wait(pid, &status, WUNTRACED), pid);
		EXPECT(status, SIGSTOP << 8 | 0x7f);
		EXPECT(both_beat(), 0);
		EXPECT(rt_wait(pid, &status, WUNTRACED | WNOHANG), 0);
		EXPECT(S2(SYS_kill, pid, SIGCONT), 0);
		EXPECT(rt_wait(pid, &status, WCONTINUED), pid);
		EXPECT(status, 0xffff);
		EXPECT(rt_wait(pid, &status, WCONTINUED | WNOHANG), 0);
	}
	EXPECT(both_beat(), 2);
	/* A stopped process still dies of SIGKILL. */
	EXPECT(S2(SYS_kill, pid, SIGSTOP), 0);
	EXPECT(rt_wait(pid, &status, WUNTRACED), pid);
	EXPECT(S2(SYS_kill, pid, SIGKILL), 0);
	EXPECT(conf_child_status(pid, &status, WAIT_MS), pid);
	EXPECT(status, SIGKILL);
	return CONF_PASS;
}

/*
 * vfork(2): the parent stays asleep until the child ends or calls exec, even
 * when a signal comes for it. They share the memory, and with vfork() itself
 * the stack.
 */
static volatile int g_vfork_done;
static volatile int g_vfork_alarms;

static void on_vfork_alarm(int sig)
{
	(void)sig;
	g_vfork_alarms++;
}

static int vfork_child(void *arg)
{
	(void)arg;
	rt_sleep_ms(120);
	g_vfork_done = 1;
	return 0;
}

int proc_vfork_outlasts_signal(void)
{
	static char stack[8192] __attribute__((aligned(16)));
	struct itimerval soon = { .it_value = { .tv_usec = 30000 } };
	int status = 0;
	long pid;
	long r;

	OK(r, rt_sigaction(SIGALRM, on_vfork_alarm, SA_RESTART, 0));
	EXPECT(S3(SYS_setitimer, ITIMER_REAL, &soon, 0), 0);
	OK(pid, rt_clone_fn(VFORK_FLAGS | SIGCHLD,
			    stack + sizeof(stack), vfork_child, 0));
	EXPECT(g_vfork_done, 1);
	EXPECT(g_vfork_alarms, 1);
	EXPECT(conf_child_status(pid, &status, WAIT_MS), pid);
	EXPECT(status, 0);
	return CONF_PASS;
}

/* waitid(2) reports only the changes it is asked for, and which one it was. */
int proc_waitid_stop_and_continue(void)
{
	siginfo_t info;
	long pid;

	OK(pid, rt_fork());
	if (pid == 0)
	{
		for (;;)
			rt_sleep_ms(1000);
	}
	/* A living child with no news: 0, and no pid in the answer. */
	info.si_pid = 1;
	EXPECT(S5(SYS_waitid, P_PID, pid, &info, WSTOPPED | WNOHANG, 0), 0);
	EXPECT(info.si_pid, 0);
	EXPECT(S2(SYS_kill, pid, SIGSTOP), 0);
	EXPECT(S5(SYS_waitid, P_PID, pid, &info, WSTOPPED, 0), 0);
	EXPECT(info.si_signo, SIGCHLD);
	EXPECT(info.si_code, CLD_STOPPED);
	EXPECT(info.si_pid, pid);
	EXPECT(info.si_status, SIGSTOP);
	EXPECT(S2(SYS_kill, pid, SIGCONT), 0);
	EXPECT(S5(SYS_waitid, P_PID, pid, &info, WCONTINUED, 0), 0);
	EXPECT(info.si_code, CLD_CONTINUED);
	EXPECT(info.si_status, SIGCONT);
	EXPECT(S2(SYS_kill, pid, SIGKILL), 0);
	rt_sleep_ms(50);
	/* An exit is not a stop, and a dead child has no more of those. */
	EXPECT_ERR(S5(SYS_waitid, P_PID, pid, &info, WSTOPPED | WNOHANG, 0),
		   ECHILD);
	EXPECT(S5(SYS_waitid, P_PID, pid, &info, WEXITED | WNOWAIT, 0), 0);
	EXPECT(info.si_code, CLD_KILLED);
	EXPECT(S5(SYS_waitid, P_PID, pid, &info, WEXITED, 0), 0);
	EXPECT(info.si_code, CLD_KILLED);
	EXPECT(info.si_status, SIGKILL);
	return CONF_PASS;
}

/* kill(2) names the process: it still ends after its leader has. */
int sig_kill_after_leader_exit(void)
{
	static char stack[16384] __attribute__((aligned(16)));
	int status = 0;
	long pid;

	OK(pid, rt_fork());
	if (pid == 0)
	{
		if (rt_clone_fn(THREAD_FLAGS, stack + sizeof(stack),
				sleep_forever, 0) < 0)
			rt_exit(122);
		S1(SYS_exit, 0);
	}
	rt_sleep_ms(100);
	EXPECT(S2(SYS_kill, pid, SIGTERM), 0);
	EXPECT(conf_child_status(pid, &status, WAIT_MS), pid);
	EXPECT(status, SIGTERM);
	return CONF_PASS;
}

static int fork_and_exit(void *arg)
{
	struct group_job *job = arg;
	long leader = S0(SYS_getpid);
	long pid = rt_fork();

	if (pid == 0)
	{
		/* Outlive the thread, then name the parent. */
		rt_sleep_ms(50);
		rt_exit(S0(SYS_getppid) == leader ? 11 : 12);
	}
	job->child = pid;
	return 0;
}

/*
 * A child belongs to the process, not to the thread that forked it: the
 * leader waits for it, also after that thread has ended.
 */
int proc_child_of_ended_thread(void)
{
	static char stack[16384] __attribute__((aligned(16)));
	int status = 0;
	long pid;

	g_job.child = 0;
	OK(pid, rt_clone_fn(THREAD_FLAGS, stack + sizeof(stack), fork_and_exit,
			    &g_job));
	while (!g_job.child)
		rt_sleep_ms(1);
	CHECK(g_job.child > 0);
	EXPECT(conf_child_status(g_job.child, &status, WAIT_MS), g_job.child);
	EXPECT(status, 11 << 8);
	return CONF_PASS;
}

static int wait_child(void *arg)
{
	struct group_job *job = arg;
	int status = 0;
	long r = S4(SYS_wait4, job->child, &status, 0, 0);

	S1(SYS_exit_group, r == job->child && status == 9 << 8 ? 5 : 6);
	return 0;
}

/* Any thread waits for a child, and the exit wakes the one that sleeps. */
int proc_thread_waits_for_child(void)
{
	static char stack[16384] __attribute__((aligned(16)));
	int status = 0;
	long pid;

	OK(pid, rt_fork());
	if (pid == 0)
	{
		g_job.child = rt_fork();
		if (g_job.child == 0)
		{
			rt_sleep_ms(100);
			rt_exit(9);
		}
		if (rt_clone_fn(THREAD_FLAGS, stack + sizeof(stack), wait_child,
				&g_job) < 0)
			rt_exit(122);
		for (;;)
			rt_sleep_ms(1000);
	}
	EXPECT(conf_child_status(pid, &status, WAIT_MS), pid);
	EXPECT(status, 5 << 8);
	return CONF_PASS;
}

/* setpgid(2) and setsid(2) from a thread act on the process. */
static int thread_setsid(void *arg)
{
	struct group_job *job = arg;

	job->child = S0(SYS_setsid);
	return 0;
}

int proc_setsid_from_thread(void)
{
	static char stack[16384] __attribute__((aligned(16)));
	int status = 0;
	long pid;

	OK(pid, rt_fork());
	if (pid == 0)
	{
		g_job.child = 0;
		if (rt_clone_fn(THREAD_FLAGS, stack + sizeof(stack),
				thread_setsid, &g_job) < 0)
			rt_exit(122);
		while (!g_job.child)
			rt_sleep_ms(1);
		pid = S0(SYS_getpid);
		if (g_job.child != pid)
			rt_exit(2);
		if (S1(SYS_getsid, 0) != pid)
			rt_exit(3);
		rt_exit(S1(SYS_getpgid, 0) == pid ? 0 : 4);
	}
	EXPECT(conf_child_status(pid, &status, WAIT_MS), pid);
	EXPECT(status, 0);
	return CONF_PASS;
}

/*
 * getpgrp(2), x86_64 only (the generic table has none): the caller's group,
 * getpgid(0), in a new session too. glibc takes it unchecked, and bash's
 * job control stops the shell when it differs from the terminal's group.
 */
int proc_getpgrp(void)
{
#ifdef SYS_getpgrp
	int status = 0;
	long pid;

	EXPECT(S0(SYS_getpgrp), S1(SYS_getpgid, 0));
	OK(pid, rt_fork());
	if (pid == 0)
	{
		if (S0(SYS_setsid) < 0)
			rt_exit(1);
		rt_exit(S0(SYS_getpgrp) == S0(SYS_getpid) ? 0 : 2);
	}
	EXPECT(conf_child_status(pid, &status, WAIT_MS), pid);
	EXPECT(status, 0);
	return CONF_PASS;
#else
	return CONF_TCONF;
#endif
}

#define TEMP_MASK_PSELECT 0
#define TEMP_MASK_PPOLL 1
#define TEMP_MASK_EPOLL 2

/*
 * A call with a temporary signal mask that a signal interrupts runs the
 * handler with that mask, then restores the caller's (Linux
 * restore_saved_sigmask_unless()). A signal pending under the caller's
 * mask and unblocked by the temporary one must reach its handler: init's
 * startpar waits for SIGCHLD this way and spun on EINTR otherwise.
 */
static int temp_mask_case(int kind)
{
	unsigned long both = SIGBIT(SIGUSR1) | SIGBIT(SIGUSR2);
	unsigned long none = 0;
	unsigned long cur = 0;
	struct timespec ts = { 5, 0 };
	struct
	{
		const void *ss;
		size_t len;
	} pack = { &none, 8 };
	long ep = -1;
	long r;
	long t0;

	g_hits = 0;
	g_mask_in_handler = 0;
	OK(r, rt_sigaction(SIGUSR1, on_signal_mask, 0, 0));
	EXPECT(S4(SYS_rt_sigprocmask, SIG_BLOCK, &both, 0, 8), 0);
	EXPECT(S2(SYS_kill, S0(SYS_getpid), SIGUSR1), 0);
	EXPECT(g_hits, 0);
	t0 = rt_now_ms();
	if (kind == TEMP_MASK_PSELECT)
		r = S6(SYS_pselect6, 0, 0, 0, 0, &ts, &pack);
	else if (kind == TEMP_MASK_PPOLL)
		r = S5(SYS_ppoll, 0, 0, &ts, &none, 8);
	else
	{
		struct
		{
			unsigned int events;
			unsigned long data;
		} __attribute__((packed)) ev;

		OK(ep, S1(SYS_epoll_create1, 0));
		r = S6(SYS_epoll_pwait, ep, &ev, 1, 5000, &none, 8);
		(void)S1(SYS_close, ep);
	}
	EXPECT(r, -EINTR);
	CHECK(rt_now_ms() - t0 < 4000);
	EXPECT(g_hits, 1);
	/* The handler ran under the temporary mask plus its own signal. */
	CHECK(!(g_mask_in_handler & SIGBIT(SIGUSR2)));
	CHECK(g_mask_in_handler & SIGBIT(SIGUSR1));
	EXPECT(S4(SYS_rt_sigprocmask, SIG_BLOCK, 0, &cur, 8), 0);
	EXPECT(cur & both, both);
	EXPECT(S4(SYS_rt_sigprocmask, SIG_UNBLOCK, &both, 0, 8), 0);
	return CONF_PASS;
}

int sig_pselect_temp_mask(void)
{
	return temp_mask_case(TEMP_MASK_PSELECT);
}

int sig_ppoll_temp_mask(void)
{
	return temp_mask_case(TEMP_MASK_PPOLL);
}

int sig_epoll_pwait_temp_mask(void)
{
	return temp_mask_case(TEMP_MASK_EPOLL);
}

int sig_resethand(void)
{
	struct ksigaction old;
	long r;

	OK(r, rt_sigaction(SIGUSR1, on_signal, SA_RESETHAND, 0));
	EXPECT(S2(SYS_kill, S0(SYS_getpid), SIGUSR1), 0);
	EXPECT(g_hits, 1);
	EXPECT(S4(SYS_rt_sigaction, SIGUSR1, 0, &old, 8), 0);
	CHECK(old.handler == SIG_DFL);
	return CONF_PASS;
}

int sig_mask_during_handler(void)
{
	unsigned long cur = 1;
	long r;

	OK(r, rt_sigaction(SIGUSR1, on_signal_mask, 0, 0));
	EXPECT(S2(SYS_kill, S0(SYS_getpid), SIGUSR1), 0);
	EXPECT(g_hits, 1);
	CHECK(g_mask_in_handler & SIGBIT(SIGUSR1));
	EXPECT(S4(SYS_rt_sigprocmask, SIG_BLOCK, 0, &cur, 8), 0);
	EXPECT(cur & SIGBIT(SIGUSR1), 0);
	g_hits = 0;
	OK(r, rt_sigaction(SIGUSR1, on_signal_mask, SA_NODEFER, 0));
	EXPECT(S2(SYS_kill, S0(SYS_getpid), SIGUSR1), 0);
	EXPECT(g_hits, 1);
	EXPECT(g_mask_in_handler & SIGBIT(SIGUSR1), 0);
	return CONF_PASS;
}

static unsigned long g_mask_after_nested;

static void raises_another(int sig)
{
	(void)S2(SYS_kill, S0(SYS_getpid), SIGUSR2);
	(void)S4(SYS_rt_sigprocmask, SIG_BLOCK, 0, &g_mask_after_nested, 8);
}

/* A handler that interrupts another gives it back the mask it ran with. */
int sig_mask_after_nested_handler(void)
{
	unsigned long cur = 0;
	long r;

	OK(r, rt_sigaction(SIGUSR1, raises_another, 0, 0));
	OK(r, rt_sigaction(SIGUSR2, on_signal, 0, 0));
	EXPECT(S2(SYS_kill, S0(SYS_getpid), SIGUSR1), 0);
	EXPECT(g_hits, 1);
	EXPECT(g_mask_after_nested, SIGBIT(SIGUSR1));
	EXPECT(S4(SYS_rt_sigprocmask, SIG_BLOCK, 0, &cur, 8), 0);
	EXPECT(cur, 0);
	return CONF_PASS;
}

/* rt_sigreturn(2) with the stack at 0, and exit(3) if that returns. */
static void sigreturn_at_0(void)
{
#ifdef __x86_64__
	__asm__ volatile("xorl %%esp, %%esp\n\t"
			 "syscall\n\t"
			 "movl $3, %%edi\n\t"
			 "movl %0, %%eax\n\t"
			 "syscall"
			 : : "i"(SYS_exit_group), "a"(SYS_rt_sigreturn));
#else
	register long nr __asm__("x8") = SYS_rt_sigreturn;

	__asm__ volatile("mov sp, %2\n\t"
			 "svc #0\n\t"
			 "mov x0, #3\n\t"
			 "mov x8, %1\n\t"
			 "svc #0"
			 : : "r"(nr), "i"(SYS_exit_group), "r"(0L));
#endif
}

/*
 * rt_sigreturn(2) without a frame to read is SIGSEGV, that a program cannot
 * put off by blocking or ignoring it.
 */
int sig_sigreturn_without_frame(void)
{
	unsigned long set = SIGBIT(SIGSEGV);
	int status = 0;
	int ignore;
	long pid;
	long r;

	for (ignore = 0; ignore < 2; ignore++)
	{
		OK(pid, rt_fork());
		if (pid == 0)
		{
			if (ignore)
				rt_sigaction(SIGSEGV, SIG_IGN, 0, 0);
			else
				S4(SYS_rt_sigprocmask, SIG_BLOCK, &set, 0, 8);
			sigreturn_at_0();
		}
		OK(r, conf_child_status(pid, &status, WAIT_MS));
		CHECK(RT_SIGNALED(status));
		EXPECT(RT_TERMSIG(status), SIGSEGV);
	}
	return CONF_PASS;
}

int sig_sigsuspend(void)
{
	unsigned long set = SIGBIT(SIGUSR1);
	unsigned long none = 0;
	unsigned long cur = 0;
	long r;

	OK(r, rt_sigaction(SIGUSR1, on_signal, 0, 0));
	EXPECT(S4(SYS_rt_sigprocmask, SIG_BLOCK, &set, 0, 8), 0);
	EXPECT(S2(SYS_kill, S0(SYS_getpid), SIGUSR1), 0);
	EXPECT(g_hits, 0);
	EXPECT_ERR(S2(SYS_rt_sigsuspend, &none, 8), EINTR);
	EXPECT(g_hits, 1);
	EXPECT(S4(SYS_rt_sigprocmask, SIG_BLOCK, 0, &cur, 8), 0);
	CHECK(cur & SIGBIT(SIGUSR1));
	return CONF_PASS;
}

int sig_nanosleep_eintr(void)
{
	struct timespec req = { 5, 0 };
	struct timespec rem = { 0, 0 };
	int status = 0;
	long parent = S0(SYS_getpid);
	long pid;
	long r;

	OK(r, rt_sigaction(SIGUSR1, on_signal, 0, 0));
	OK(pid, rt_fork());
	if (pid == 0)
	{
		rt_sleep_ms(100);
		rt_exit(S2(SYS_kill, parent, SIGUSR1) == 0 ? 0 : 1);
	}
	EXPECT_ERR(S2(SYS_nanosleep, &req, &rem), EINTR);
	EXPECT(g_hits, 1);
	CHECK(rem.tv_sec < 5 && (rem.tv_sec > 0 || rem.tv_nsec > 0));
	EXPECT(conf_child_status(pid, &status, WAIT_MS), pid);
	return CONF_PASS;
}

int sig_sigchld_on_exit(void)
{
	int status = 0;
	long pid;
	long r;

	OK(r, rt_sigaction(SIGCHLD, on_signal, 0, 0));
	OK(pid, spawn_exit(0));
	EXPECT(conf_child_status(pid, &status, WAIT_MS), pid);
	EXPECT(g_hits, 1);
	EXPECT(g_last_sig, SIGCHLD);
	return CONF_PASS;
}

/* No child of this process is left to wait for, nor was one of @pid. */
static int left_nothing(long pid)
{
	int status = 0;

	return pid > 0 && rt_wait(-1, &status, 0) == -ECHILD &&
	       S2(SYS_kill, pid, 0) == -ESRCH;
}

static int vfork_exits(void *arg)
{
	(void)arg;
	return 0;
}

static int ignores_children(void)
{
	static char stack[8192] __attribute__((aligned(16)));
	int status = 0;
	long pid;

	if (rt_sigaction(SIGCHLD, SIG_IGN, 0, 0) != 0)
		return 1;
	pid = rt_fork();
	if (pid == 0)
	{
		/* It ends in the wait of its parent, which that ends. */
		rt_sleep_ms(50);
		rt_exit(0);
	}
	if (!left_nothing(pid))
		return 2;
	/* vfork(2), and posix_spawn(3) by it, still return at its end. */
	if (!left_nothing(rt_clone_fn(VFORK_FLAGS | SIGCHLD, stack + sizeof(stack),
				      vfork_exits, 0)))
		return 7;
	if (rt_sigaction(SIGCHLD, on_signal, CONF_SA_NOCLDWAIT, 0) != 0)
		return 3;
	pid = spawn_exit(0);
	while (pid > 0 && g_hits == 0)
		rt_sleep_ms(1);
	if (!left_nothing(pid) || g_hits != 1)
		return 4;
	/* One that stops being ignored is there to be waited for. */
	if (rt_sigaction(SIGCHLD, SIG_DFL, 0, 0) != 0)
		return 5;
	pid = spawn_exit(3);
	return pid > 0 && rt_wait(pid, &status, 0) == pid && status == 3 << 8 ? 0 : 6;
}

/*
 * sigaction(2): the children of a process that ignores SIGCHLD, or has
 * SA_NOCLDWAIT, leave no zombies; a wait is ECHILD once all of them ended.
 */
int proc_sigchld_autoreap(void)
{
	int status = 0;
	long pid;

	OK(pid, rt_fork());
	if (pid == 0)
		rt_exit(ignores_children());
	EXPECT(conf_child_status(pid, &status, WAIT_MS), pid);
	EXPECT(status, 0);
	return CONF_PASS;
}

/*
 * A floating-point trap reports which exception it was in si_code (Linux
 * math_error() / fpu__exception_code()): an unmasked x87 divide by zero
 * is FPE_FLTDIV. It runs in a child whose SA_SIGINFO handler exits with
 * the si_code it got. Only x87 is tested: QEMU TCG never raises the SSE
 * trap (#XM), and arm64 cores trap FP exceptions only optionally (QEMU's
 * do not).
 */
#define CONF_FPE_FLTDIV 3
#define CONF_SA_SIGINFO 4UL

static void exit_with_si_code(int sig, void *info, void *uc)
{
	(void)sig;
	(void)uc;
	rt_exit(((const int *)info)[2]);
}

#if defined(__x86_64__)
static void raise_x87_div_zero(void)
{
	static const float zero = 0.0f;
	unsigned short cw;

	__asm__ volatile("fninit; fnstcw %0" : "=m"(cw));
	cw &= (unsigned short)~(1U << 2);	/* ZM */
	__asm__ volatile("fldcw %0" : : "m"(cw));
	__asm__ volatile("fld1; fdivs %0; fwait" : : "m"(zero) : "st");
}

int sig_fpe_si_code(void)
{
	int status = 0;
	long pid;

	OK(pid, rt_fork());
	if (pid == 0)
	{
		if (rt_sigaction(SIGFPE,
				 (void (*)(int))(void (*)(void))exit_with_si_code,
				 CONF_SA_SIGINFO, 0) != 0)
			rt_exit(100);
		raise_x87_div_zero();
		rt_exit(101);	/* no trap */
	}
	EXPECT(conf_child_status(pid, &status, WAIT_MS), pid);
	CHECK(RT_EXITED(status));
	EXPECT(RT_EXITCODE(status), CONF_FPE_FLTDIV);
	return CONF_PASS;
}
#else
int sig_fpe_si_code(void)
{
	return CONF_TCONF;
}
#endif

/*
 * An instruction user mode may not execute is SIGILL with the code Linux
 * gives it: x86 ud2 is ILL_ILLOPN (do_error_trap() for #UD); an arm64
 * access to a system register EL0 is denied, here the EL1 physical timer
 * (CNTKCTL_EL1.EL0PTEN clear), is ILL_ILLOPC (do_sysinstr() without an
 * emulation hook).
 */
static void raise_illegal(void)
{
#if defined(__x86_64__)
	__asm__ volatile("ud2");
#else
	unsigned long v;

	__asm__ volatile("mrs %0, cntp_ctl_el0" : "=r"(v));
	(void)v;
#endif
}

int sig_ill_si_code(void)
{
	int status = 0;
	long pid;

	OK(pid, rt_fork());
	if (pid == 0)
	{
		if (rt_sigaction(SIGILL,
				 (void (*)(int))(void (*)(void))exit_with_si_code,
				 CONF_SA_SIGINFO, 0) != 0)
			rt_exit(100);
		raise_illegal();
		rt_exit(101);	/* no trap */
	}
	EXPECT(conf_child_status(pid, &status, WAIT_MS), pid);
	CHECK(RT_EXITED(status));
#if defined(__x86_64__)
	EXPECT(RT_EXITCODE(status), 2);	/* ILL_ILLOPN */
#else
	EXPECT(RT_EXITCODE(status), 1);	/* ILL_ILLOPC */
#endif
	return CONF_PASS;
}


static int simd_width(void)
{
#if defined(__x86_64__)
	unsigned int a, b, c, d, lo, hi;

	__asm__ volatile("cpuid" : "=a"(a), "=b"(b), "=c"(c), "=d"(d)
			 : "a"(1), "c"(0));
	(void)a;
	(void)b;
	(void)d;
	/* A CPU with XSAVE and AVX: Linux always lets programs use AVX. */
	if ((c & (1U << 26)) && (c & (1U << 28)) && !(c & (1U << 27)))
		return 0;
	if (!(c & (1U << 27)) || !(c & (1U << 28)))
		return 16;
	__asm__ volatile("xgetbv" : "=a"(lo), "=d"(hi) : "c"(0));
	(void)hi;
	return (lo & 6U) == 6U ? 32 : 16;
#else
	return 16;
#endif
}

static void simd_set(const unsigned char *v, int width)
{
#if defined(__x86_64__)
	if (width == 32)
		__asm__ volatile("vmovdqu (%0), %%ymm15" : : "r"(v) : "memory");
	else
		__asm__ volatile("movdqu (%0), %%xmm15" : : "r"(v) : "memory");
#else
	(void)width;
	__asm__ volatile("ldr q15, [%0]" : : "r"(v) : "memory", "v15");
#endif
}

static void simd_get(unsigned char *v, int width)
{
#if defined(__x86_64__)
	if (width == 32)
		__asm__ volatile("vmovdqu %%ymm15, (%0)" : : "r"(v) : "memory");
	else
		__asm__ volatile("movdqu %%xmm15, (%0)" : : "r"(v) : "memory");
#else
	(void)width;
	__asm__ volatile("str q15, [%0]" : : "r"(v) : "memory");
#endif
}

static void simd_fill(unsigned char *v, unsigned char seed)
{
	int i;

	for (i = 0; i < SIMD_MAX; i++)
		v[i] = (unsigned char)(seed + i * 7);
}

static volatile int g_simd_width;
static volatile int g_simd_xstate;	/* the frame said XSAVE state */

/*
 * Clobber the register, then write a new value into the frame: on
 * rt_sigreturn the interrupted code gets the frame's value (Linux
 * restore_sigcontext()).
 */
static void simd_handler(int sig, siginfo_t *info, void *uctx)
{
	unsigned char v[SIMD_MAX];

	(void)sig;
	(void)info;
	simd_fill(v, 0x55);
	simd_set(v, g_simd_width);
#if defined(__x86_64__)
	{
		unsigned char *fp;
		unsigned int magic;
		int i;

		__builtin_memcpy(&fp, (unsigned char *)uctx + UC_FPREGS_OFF, sizeof(fp));
		__builtin_memcpy(&magic, fp + FX_SW_MAGIC_OFF, sizeof(magic));
		g_simd_xstate = magic == 0x46505853U;
		simd_fill(v, 0x90);
		for (i = 0; i < 16; i++)
			fp[FX_XMM_OFF + 15 * 16 + i] = v[i];
		if (g_simd_width == 32 && g_simd_xstate)
		{
			for (i = 0; i < 16; i++)
				fp[XS_YMMH_OFF + 15 * 16 + i] = v[16 + i];
		}
	}
#else
	(void)uctx;
#endif
}

/*
 * The SIMD registers are the task's own: a context switch to a process
 * that sets them, and a handler that clobbers them, leave them intact;
 * a handler that edits the frame sets what the code resumes with. With
 * the AVX state enabled the frame is XSAVE state (FP_XSTATE_MAGIC1) and
 * the upper halves of ymm survive too.
 */
int proc_simd_state_preserved(void)
{
	struct ksigaction old;
	unsigned char want[SIMD_MAX], got[SIMD_MAX];
	int width = simd_width();
	int status = 0, i;
	long pid;

	g_simd_width = width;
	rt_diag("simd_width=", width);
	CHECK(width != 0);
	pid = rt_fork();
	CHECK(pid >= 0);
	if (pid == 0)
	{
		simd_fill(want, 0x33);
		for (;;)
		{
			simd_set(want, width);
			(void)S0(SYS_sched_yield);
		}
	}
	simd_fill(want, 0x11);
	simd_set(want, width);
	for (i = 0; i < 50; i++)
		(void)S0(SYS_sched_yield);
	for (i = 0; i < SIMD_MAX; i++)
		got[i] = 0;
	simd_get(got, width);
	EXPECT(S2(SYS_kill, pid, SIGKILL), 0);
	EXPECT(conf_child_status(pid, &status, 5000), pid);
	CHECK(rt_memeq(got, want, (size_t)width));

	EXPECT(rt_sigaction(SIGUSR1,
			    (void (*)(int))(void (*)(void))simd_handler,
			    SA_SIGINFO, &old), 0);
	g_simd_xstate = 0;
	simd_set(want, width);
	EXPECT(S2(SYS_kill, S0(SYS_getpid), SIGUSR1), 0);
	for (i = 0; i < SIMD_MAX; i++)
		got[i] = 0;
	simd_get(got, width);
	EXPECT(S4(SYS_rt_sigaction, SIGUSR1, &old, 0, 8), 0);
	rt_diag("frame_xstate=", g_simd_xstate);
#if defined(__x86_64__)
	simd_fill(want, 0x90);
	if (width == 32)
		CHECK(g_simd_xstate);
#endif
	CHECK(rt_memeq(got, want, (size_t)width));
	return CONF_PASS;
}

/* A child of clone(2) with @flags that opens, and closes, a descriptor. */
static long clone_files_child(unsigned long flags, long close_fd)
{
	long pid = S5(SYS_clone, flags | SIGCHLD, 0, 0, 0, 0);
	int status = 0;
	long fd;

	if (pid == 0)
	{
		S1(SYS_close, close_fd);
		fd = S4(SYS_openat, AT_FDCWD, "/", O_RDONLY, 0);
		rt_exit(fd < 0 ? 0 : (int)fd);
	}
	if (pid < 0)
		return pid;
	if (conf_child_status(pid, &status, 5000) != pid)
		return -ECHILD;
	return RT_EXITED(status) ? RT_EXITCODE(status) : -EIO;
}

/* CLONE_FILES without CLONE_THREAD: two processes, one descriptor table. */
int proc_clone_files(void)
{
	int p[2];
	long fd;

	EXPECT(S2(SYS_pipe2, p, 0), 0);
	/* The lowest free number is the one just closed: p[0]. */
	OK(fd, clone_files_child(0, p[0]));
	EXPECT(fd, p[0]);
	EXPECT_ERR(S3(SYS_lseek, p[0], 0, SEEK_CUR), ESPIPE);
	OK(fd, clone_files_child(CONF_CLONE_FILES, p[0]));
	EXPECT(fd, p[0]);
	EXPECT(S3(SYS_lseek, p[0], 0, SEEK_CUR), 0);
	return CONF_PASS;
}
