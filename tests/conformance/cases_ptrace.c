/* SPDX-License-Identifier: GPL-3.0-only */
/**
 * IR0 Kernel — Conformance suite
 * Copyright (C) 2026  Iván Rodriguez
 *
 * File: cases_ptrace.c
 * Description: ptrace(2) as Linux runs it: a tracer sees its tracee's
 *              stops in wait(2), decides its signals, reads its syscalls,
 *              registers and memory, and lets it go.
 */

#include "conf.h"
#include <signal.h>
#include <elf.h>
#include <sys/mman.h>
#include <time.h>

#define WAIT_MS 5000L
#define SYSCALL_STOPS_MAX 40
#define UNKNOWN_NR 9999
#define PEEK_WORD 0x1234L
#define POKE_WORD 42L
#define ALARM_COUNT 30
#define WAKE_COUNT 200
#define ALARM_STOPS_MAX 200000
#define VDSO_READS 50
#define VDSO_STOPS_MAX 400
/* vdso(7): the name of clock_gettime() in the vDSO of each ISA. */
#if defined(__x86_64__)
#define VDSO_CLOCK_GETTIME "__vdso_clock_gettime"
/* Words of NT_PRSTATUS: orig_rax and rax. */
#define REG_CALL 15
#define REG_RESULT 10
#else
#define VDSO_CLOCK_GETTIME "__kernel_clock_gettime"
/* x0 of NT_PRSTATUS; the number has a register set of its own. */
#define REG_RESULT 0
#define PT_NT_ARM_SYSTEM_CALL 0x404
#endif

/* <linux/ptrace.h> values, not in every libc. */
#define PT_TRACEME 0
#define PT_PEEKTEXT 1
#define PT_PEEKDATA 2
#define PT_POKETEXT 4
#define PT_POKEDATA 5
#define PT_CONT 7
#define PT_ATTACH 16
#define PT_DETACH 17
#define PT_SYSCALL 24
#define PT_SETOPTIONS 0x4200
#define PT_GETEVENTMSG 0x4201
#define PT_GETSIGINFO 0x4202
#define PT_GETREGSET 0x4204
#define PT_SEIZE 0x4206
#define PT_INTERRUPT 0x4207
#define PT_LISTEN 0x4208
#define PT_GET_SYSCALL_INFO 0x420e
#define PT_O_TRACESYSGOOD 0x01
#define PT_O_TRACEFORK 0x02
#define PT_O_TRACEVFORK 0x04
#define PT_O_TRACECLONE 0x08
#define PT_O_TRACEEXEC 0x10
#define PT_O_TRACEVFORKDONE 0x20
#define PT_O_TRACEEXIT 0x40
/* No PTRACE_O_* has this bit. */
#define PT_O_INVALID 0x1000000
#define PT_EVENT_FORK 1
#define PT_EVENT_VFORK 2
#define PT_EVENT_CLONE 3
#define PT_EVENT_EXEC 4
#define PT_EVENT_VFORK_DONE 5
#define PT_EVENT_EXIT 6
#define PT_EVENT_STOP 128
/* <linux/sched.h> and <linux/wait.h>. */
#define PT_CLONE_VM 0x100
#define PT_CLONE_VFORK 0x4000
#define PT_CLONE_NEWPID 0x20000000
#define PT_WALL 0x40000000
/* VM, FS, FILES, SIGHAND, THREAD. */
#define PT_THREAD_FLAGS 0x00010f00UL
/* What was let run has ended by then. */
#define EXIT_SETTLE_MS 100
#define PT_INFO_ENTRY 1
#define PT_INFO_EXIT 2
#define PT_NT_PRSTATUS 1
#define PT_NT_PRFPREG 2
#define PT_NT_ARM_TLS 0x401
#define PT_SETREGSET 0x4205
/* The FP registers of each ISA: their size, and where the 7th vector is. */
#if defined(__x86_64__)
#define FP_BYTES 512
#define FP_VEC7 (160 + 7 * 16)
#else
#define FP_BYTES 528
#define FP_VEC7 (7 * 16)
#endif

#define PT_STOPPED(s) (((s) & 0xff) == 0x7f)
#define PT_STOPSIG(s) (((s) >> 8) & 0xff)
#define PT_EVENT(s) (((s) >> 8) & 0xffff)
#define STRESS_TRACEES 6
#define STRESS_CALLS 1500
#define STRESS_MS 30000L
/* The stress runs this long, then winds down: a slow CPU does less of it. */
#define STRESS_RUN_MS 5000L
#define STRESS_CHURN 2

/* struct ptrace_syscall_info. */
struct pt_syscall_info
{
	unsigned char op;
	unsigned char pad[3];
	unsigned int arch;
	unsigned long ip;
	unsigned long sp;
	union
	{
		struct
		{
			unsigned long nr;
			unsigned long args[6];
		} entry;
		struct
		{
			long rval;
			unsigned char is_error;
		} exit;
	} u;
};

struct pt_iovec
{
	void *base;
	unsigned long len;
};

static volatile long g_word = PEEK_WORD;
/* Read-only data, and pages of it that nothing reads before the test. */
static const volatile long g_ro_word = PEEK_WORD;
static const long g_cold[1024] __attribute__((aligned(4096))) = { 77 };
/* The read end a seized child waits on until the tracer holds it. */
static int g_go[2];

static long pt(long request, long pid, long addr, long data)
{
	return S4(SYS_ptrace, request, pid, addr, data);
}

/*
 * A child traced by this process, stopped by its own SIGSTOP; once let go
 * it runs @body, which does not return.
 */
static long traced_child(void (*body)(void))
{
	long pid = rt_fork();

	if (pid == 0)
	{
		if (pt(PT_TRACEME, 0, 0, 0) != 0)
			rt_exit(120);
		(void)S2(SYS_kill, S0(SYS_getpid), SIGSTOP);
		body();
	}
	return pid;
}

/* The next stop of @pid, or -1 when it is not a stop. */
static int next_stop(long pid, int *status)
{
	if (conf_child_status(pid, status, WAIT_MS) != pid ||
	    !PT_STOPPED(*status))
		return -1;
	return PT_STOPSIG(*status);
}

static void exit_seven(void)
{
	rt_exit(7);
}

static void raise_two(void)
{
	(void)S2(SYS_kill, S0(SYS_getpid), SIGUSR1);
	(void)S2(SYS_kill, S0(SYS_getpid), SIGUSR2);
	rt_exit(3);
}

static void call_getppid(void)
{
	(void)S0(SYS_getppid);
	rt_exit(0);
}

/* A number no Linux ABI assigns: ENOSYS, as the child checks. */
static void call_unknown(void)
{
	rt_exit(S0(UNKNOWN_NR) == -ENOSYS ? 0 : 1);
}

static void exit_word(void)
{
	rt_exit((int)g_word);
}

/* fork(2) a child that exits 9; exit 6 once it is reaped with that code. */
static void fork_reap_nine(void)
{
	int status = 0;
	long child = rt_fork();

	if (child == 0)
		rt_exit(9);
	if (child < 0 || rt_wait(child, &status, 0) != child)
		rt_exit(100);
	rt_exit(RT_EXITED(status) && RT_EXITCODE(status) == 9 ? 6 : 101);
}

/* As fork_reap_nine, once the tracer writes to g_go. */
static void wait_go_fork(void)
{
	char c;

	(void)S3(SYS_read, g_go[0], &c, 1);
	fork_reap_nine();
}

/*
 * vfork(2) a child that exits 4 at once: nothing but inline syscalls runs
 * on the shared stack. Exit with the child's code.
 */
static void vfork_exit_four(void)
{
	int status = 0;
	long child = S5(SYS_clone, PT_CLONE_VM | PT_CLONE_VFORK | SIGCHLD, 0,
			0, 0, 0);

	if (child == 0)
		(void)S1(SYS_exit, 4);
	if (child < 0 || rt_wait(child, &status, 0) != child)
		rt_exit(100);
	rt_exit(RT_EXITED(status) ? RT_EXITCODE(status) : 101);
}

/* clone(2) with no exit signal: a CLONE event; __WALL reaps it. */
static void clone_reap_nine(void)
{
	int status = 0;
	long child = S5(SYS_clone, 0, 0, 0, 0, 0);

	if (child == 0)
		rt_exit(9);
	if (child < 0 || rt_wait(child, &status, PT_WALL) != child)
		rt_exit(100);
	rt_exit(RT_EXITED(status) && RT_EXITCODE(status) == 9 ? 6 : 101);
}

static void exit_ro_word(void)
{
	rt_exit((int)g_ro_word);
}

static void exec_exit_five(void)
{
	char *argv[] = { (char *)conf_self, (char *)"--probe", (char *)"exit",
			 (char *)"5", 0 };

	(void)S3(SYS_execve, conf_self, argv, 0);
	rt_exit(121);
}

/* Exit 7 once the parent writes to g_go: until then asleep in read(2). */
static void read_go_exit_seven(void)
{
	char c;

	(void)S3(SYS_read, g_go[0], &c, 1);
	rt_exit(7);
}

static volatile int g_alarms;

static void on_alarm(int sig)
{
	(void)sig;
	g_alarms++;
}

/* Calls getppid(2) under a fast SIGALRM until ALARM_COUNT came, exit 0. */
static void calls_under_alarms(void)
{
	struct itimerval every = { { 0, 2000 }, { 0, 2000 } };

	if (rt_sigaction(SIGALRM, on_alarm, SA_RESTART, 0) != 0 ||
	    S3(SYS_setitimer, ITIMER_REAL, &every, 0) != 0)
		rt_exit(120);
	while (g_alarms < ALARM_COUNT)
		(void)S0(SYS_getppid);
	rt_exit(0);
}

/* struct pollfd. */
struct pt_pollfd
{
	int fd;
	short events;
	short revents;
};

/* Waits in ppoll(2) for each of WAKE_COUNT bytes on g_go, then exit 0. */
static void poll_wakes(void)
{
	struct pt_pollfd pfd = { 0, 1 /* POLLIN */, 0 };
	char c;
	int i;

	pfd.fd = g_go[0];
	for (i = 0; i < WAKE_COUNT; i++)
	{
		if (S5(SYS_ppoll, &pfd, 1, 0, 0, 8) != 1 ||
		    S3(SYS_read, g_go[0], &c, 1) != 1)
			rt_exit(121);
	}
	rt_exit(0);
}

static void sleep_forever(void)
{
	for (;;)
		rt_sleep_ms(1000);
}

/* PTRACE_TRACEME: the child's SIGSTOP is a stop its parent waits for. */
int ptrace_traceme_stop(void)
{
	int status = 0;
	long pid = traced_child(exit_seven);

	CHECK(pid > 0);
	EXPECT(next_stop(pid, &status), SIGSTOP);
	EXPECT(pt(PT_CONT, pid, 0, 0), 0);
	EXPECT(conf_child_status(pid, &status, WAIT_MS), pid);
	CHECK(RT_EXITED(status));
	EXPECT(RT_EXITCODE(status), 7);
	return CONF_PASS;
}

/*
 * Each signal stops the tracee first; resuming with 0 drops it, with
 * another signal delivers that one instead.
 */
int ptrace_signal_stops(void)
{
	siginfo_t info;
	int status = 0;
	long pid = traced_child(raise_two);

	CHECK(pid > 0);
	EXPECT(next_stop(pid, &status), SIGSTOP);
	EXPECT(pt(PT_CONT, pid, 0, 0), 0);
	EXPECT(next_stop(pid, &status), SIGUSR1);
	EXPECT(pt(PT_GETSIGINFO, pid, 0, (long)&info), 0);
	EXPECT(info.si_signo, SIGUSR1);
	EXPECT(pt(PT_CONT, pid, 0, 0), 0);
	EXPECT(next_stop(pid, &status), SIGUSR2);
	EXPECT(pt(PT_CONT, pid, 0, SIGTERM), 0);
	EXPECT(conf_child_status(pid, &status, WAIT_MS), pid);
	CHECK(RT_SIGNALED(status));
	EXPECT(RT_TERMSIG(status), SIGTERM);
	return CONF_PASS;
}

static volatile long g_vec[2] = { 0x1122334455667788L, 0x0102030405060708L };

/* Stops with g_vec[0] in the 7th vector register; exits 0 with [1] there. */
static void hold_vector(void)
{
	long out = 0;

#if defined(__x86_64__)
	__asm__ volatile("movq %1, %%xmm7\n\t"
			 "syscall\n\t"
			 "movq %%xmm7, %0"
			 : "=m"(out)
			 : "m"(g_vec[0]), "a"(SYS_kill),
			   "D"(S0(SYS_getpid)), "S"(SIGSTOP)
			 : "rcx", "r11", "xmm7", "memory");
#else
	/* A system call of its own: it would take x8 from under the next. */
	const long self = S0(SYS_getpid);
	register long nr __asm__("x8") = SYS_kill;
	register long pid __asm__("x0") = self;
	register long sig __asm__("x1") = SIGSTOP;

	__asm__ volatile("ldr d7, %1\n\t"
			 "svc #0\n\t"
			 "str d7, %0"
			 : "=m"(out), "+m"(g_vec[0]), "+r"(pid)
			 : "r"(nr), "r"(sig)
			 : "v7", "memory");
#endif
	rt_exit(out == g_vec[1] ? 0 : 1);
}

/* A tracer reads and writes the FP registers of its tracee. */
int ptrace_fp_regset(void)
{
	static unsigned char fp[FP_BYTES + 8] __attribute__((aligned(16)));
	struct pt_iovec iov = { fp, sizeof(fp) };
	int status = 0;
	long word;
	long pid = traced_child(hold_vector);

	CHECK(pid > 0);
	EXPECT(next_stop(pid, &status), SIGSTOP);
	EXPECT(pt(PT_CONT, pid, 0, 0), 0);
	EXPECT(next_stop(pid, &status), SIGSTOP);
	EXPECT(pt(PT_GETREGSET, pid, PT_NT_PRFPREG, (long)&iov), 0);
	EXPECT(iov.len, FP_BYTES);
	__builtin_memcpy(&word, fp + FP_VEC7, sizeof(word));
	EXPECT(word, g_vec[0]);
	__builtin_memcpy(fp + FP_VEC7, (const void *)&g_vec[1], sizeof(word));
	EXPECT(pt(PT_SETREGSET, pid, PT_NT_PRFPREG, (long)&iov), 0);
	iov.len = 6;
	EXPECT_ERR(pt(PT_GETREGSET, pid, PT_NT_PRFPREG, (long)&iov), EINVAL);
#if defined(__aarch64__)
	/* TPIDR_EL0, of all the threads of this image the same. */
	iov.len = sizeof(fp);
	EXPECT(pt(PT_GETREGSET, pid, PT_NT_ARM_TLS, (long)&iov), 0);
	CHECK(iov.len >= sizeof(word));
	__asm__ volatile("mrs %0, tpidr_el0" : "=r"(word));
	EXPECT(*(long *)fp, word);
	EXPECT(pt(PT_SETREGSET, pid, PT_NT_ARM_TLS, (long)&iov), 0);
#endif
	EXPECT(pt(PT_CONT, pid, 0, 0), 0);
	EXPECT(conf_child_status(pid, &status, WAIT_MS), pid);
	EXPECT(status, 0);
	return CONF_PASS;
}

static char *g_guarded;

static void fault_handler(int sig, siginfo_t *info, void *uctx)
{
	(void)uctx;
	rt_exit(sig == SIGSEGV && info->si_addr == g_guarded + 8 ? 42 : 1);
}

static void fault_with_handler(void)
{
	(void)rt_sigaction(SIGSEGV, (void (*)(int))(void *)fault_handler,
			   SA_SIGINFO, 0);
	*(volatile char *)(g_guarded + 8) = 1;
	rt_exit(2);
}

static void fault_while_blocked(void)
{
	unsigned long mask = 1UL << (SIGSEGV - 1);

	(void)S4(SYS_rt_sigprocmask, SIG_BLOCK, &mask, 0, 8);
	*(volatile char *)(g_guarded + 8) = 1;
	rt_exit(2);
}

/*
 * The signal of a fault stops the tracee too, with the address in its
 * siginfo. Dropped, the instruction faults again; delivered, the handler runs
 * or the task dies, also when it had the signal blocked.
 */
int ptrace_fault_stops(void)
{
	void (*const body[])(void) = { fault_with_handler,
				       fault_while_blocked };
	siginfo_t info;
	int status;
	long pid;
	long at;
	int i;
	int n;

	OK(at, S6(SYS_mmap, 0, 4096, PROT_NONE,
		  MAP_PRIVATE | MAP_ANONYMOUS, -1, 0));
	g_guarded = (char *)at;
	for (i = 0; i < 2; i++)
	{
		pid = traced_child(body[i]);
		CHECK(pid > 0);
		EXPECT(next_stop(pid, &status), SIGSTOP);
		for (n = 0; n < 2; n++)
		{
			EXPECT(pt(PT_CONT, pid, 0, 0), 0);
			EXPECT(next_stop(pid, &status), SIGSEGV);
			EXPECT(pt(PT_GETSIGINFO, pid, 0, (long)&info), 0);
			EXPECT(info.si_signo, SIGSEGV);
			EXPECT(info.si_code, SEGV_ACCERR);
			EXPECT((long)info.si_addr, (long)(g_guarded + 8));
		}
		EXPECT(pt(PT_CONT, pid, 0, SIGSEGV), 0);
		EXPECT(conf_child_status(pid, &status, WAIT_MS), pid);
		if (i == 0)
			EXPECT(status, 42 << 8);
		else
			EXPECT(RT_TERMSIG(status), SIGSEGV);
	}
	S2(SYS_munmap, g_guarded, 4096);
	return CONF_PASS;
}

typedef int (*vdso_clock_fn)(long clock, struct timespec *ts);

/* @name in the dynamic symbols of the vDSO (what libc's lookup does), or NULL. */
static void *vdso_sym(const char *name)
{
	const Elf64_Ehdr *eh = (const Elf64_Ehdr *)rt_getauxval(AT_SYSINFO_EHDR);
	const Elf64_Phdr *ph;
	const Elf64_Dyn *dyn = NULL;
	const Elf64_Sym *sym = NULL;
	const Elf32_Word *hash = NULL;
	const char *str = NULL;
	uintptr_t bias = 0;
	Elf32_Word i;
	int n;

	if (!eh)
		return NULL;
	ph = (const Elf64_Phdr *)((const char *)eh + eh->e_phoff);
	for (n = 0; n < eh->e_phnum; n++)
	{
		if (ph[n].p_type == PT_LOAD && ph[n].p_offset == 0)
			bias = (uintptr_t)eh - ph[n].p_vaddr;
		else if (ph[n].p_type == PT_DYNAMIC)
			dyn = (const Elf64_Dyn *)((const char *)eh + ph[n].p_offset);
	}
	for (; dyn && dyn->d_tag != DT_NULL; dyn++)
	{
		if (dyn->d_tag == DT_SYMTAB)
			sym = (const Elf64_Sym *)(dyn->d_un.d_ptr + bias);
		else if (dyn->d_tag == DT_STRTAB)
			str = (const char *)(dyn->d_un.d_ptr + bias);
		else if (dyn->d_tag == DT_HASH)
			hash = (const Elf32_Word *)(dyn->d_un.d_ptr + bias);
	}
	if (!sym || !str || !hash)
		return NULL;
	for (i = 0; i < hash[1]; i++)
	{
		const char *a = str + sym[i].st_name;
		const char *b = name;

		while (*a && *a == *b)
			a++, b++;
		if (*a == *b && sym[i].st_shndx != SHN_UNDEF)
			return (void *)(sym[i].st_value + bias);
	}
	return NULL;
}

static long ts_ns(const struct timespec *ts)
{
	return ts->tv_sec * 1000000000L + ts->tv_nsec;
}

/*
 * Reads the clocks through the vDSO, then once through the system call
 * between two vDSO reads: exit 0 when each read follows the one before.
 */
static void read_vdso_clocks(void)
{
	vdso_clock_fn clock_fn = (vdso_clock_fn)vdso_sym(VDSO_CLOCK_GETTIME);
	static const long clocks[] = { CLOCK_MONOTONIC, CLOCK_REALTIME,
				       CLOCK_MONOTONIC_COARSE, CLOCK_BOOTTIME };
	struct timespec a;
	struct timespec b;
	struct timespec c;
	unsigned int k;
	int i;

	if (!clock_fn)
		rt_exit(100);
	for (k = 0; k < sizeof(clocks) / sizeof(clocks[0]); k++)
	{
		if (clock_fn(clocks[k], &a) != 0)
			rt_exit(101);
		for (i = 0; i < VDSO_READS; i++)
		{
			if (clock_fn(clocks[k], &b) != 0 || ts_ns(&b) < ts_ns(&a) ||
			    b.tv_nsec < 0 || b.tv_nsec >= 1000000000L)
				rt_exit(102);
			a = b;
		}
	}
	if (clock_fn(CLOCK_MONOTONIC, &a) != 0 ||
	    S2(SYS_clock_gettime, CLOCK_MONOTONIC, &b) != 0 ||
	    clock_fn(CLOCK_MONOTONIC, &c) != 0)
		rt_exit(103);
	if (ts_ns(&a) > ts_ns(&b) || ts_ns(&b) > ts_ns(&c))
		rt_exit(104);
	rt_exit(0);
}

/*
 * vdso(7): clock_gettime() in the vDSO reads the clock without entering
 * the kernel, so a tracer sees only the one real call, and its times agree
 * with those of the system call.
 */
int vdso_clock_gettime_no_syscall(void)
{
	struct pt_syscall_info info;
	int clock_calls = 0;
	int status = 0;
	long pid = traced_child(read_vdso_clocks);
	int i;

	CHECK(pid > 0);
	EXPECT(next_stop(pid, &status), SIGSTOP);
	EXPECT(pt(PT_SETOPTIONS, pid, 0, PT_O_TRACESYSGOOD), 0);
	for (i = 0; i < VDSO_STOPS_MAX; i++)
	{
		EXPECT(pt(PT_SYSCALL, pid, 0, 0), 0);
		EXPECT(conf_child_status(pid, &status, WAIT_MS), pid);
		if (!PT_STOPPED(status))
			break;
		CHECK(pt(PT_GET_SYSCALL_INFO, pid, sizeof(info),
			 (long)&info) > 0);
		if (info.op == PT_INFO_ENTRY &&
		    info.u.entry.nr == SYS_clock_gettime)
			clock_calls++;
	}
	CHECK(RT_EXITED(status));
	EXPECT(RT_EXITCODE(status), 0);
	EXPECT(clock_calls, 1);
	return CONF_PASS;
}

/*
 * PTRACE_SYSCALL stops at the entry and the exit of each call, with
 * SIGTRAP | 0x80 under PTRACE_O_TRACESYSGOOD; the call and its result
 * are in PTRACE_GET_SYSCALL_INFO, the registers in PTRACE_GETREGSET.
 */
int ptrace_syscall_stops(void)
{
	struct pt_syscall_info info;
	unsigned long regs[64];
	struct pt_iovec iov;
	int saw_entry = 0;
	int saw_exit = 0;
	unsigned long message;
	siginfo_t si;
	int status = 0;
	long pid = traced_child(call_getppid);
	int i;

	CHECK(pid > 0);
	EXPECT(next_stop(pid, &status), SIGSTOP);
	EXPECT(pt(PT_SETOPTIONS, pid, 0, PT_O_TRACESYSGOOD), 0);
	for (i = 0; i < SYSCALL_STOPS_MAX; i++)
	{
		EXPECT(pt(PT_SYSCALL, pid, 0, 0), 0);
		EXPECT(conf_child_status(pid, &status, WAIT_MS), pid);
		if (!PT_STOPPED(status))
			break;
		EXPECT(PT_STOPSIG(status), SIGTRAP | 0x80);
		CHECK(pt(PT_GET_SYSCALL_INFO, pid, sizeof(info),
			 (long)&info) > 0);
		CHECK(info.arch != 0);
		/* PTRACE_EVENTMSG_SYSCALL_ENTRY and _EXIT are the same numbers. */
		EXPECT(pt(PT_GETEVENTMSG, pid, 0, (long)&message), 0);
		EXPECT(message, info.op);
		EXPECT(pt(PT_GETSIGINFO, pid, 0, (long)&si), 0);
		EXPECT(si.si_signo, SIGTRAP);
		EXPECT(si.si_code, SIGTRAP | 0x80);
		EXPECT(si.si_pid, pid);
		if (info.op == PT_INFO_ENTRY && info.u.entry.nr == SYS_getppid)
		{
			saw_entry = 1;
			iov.base = regs;
			iov.len = sizeof(regs);
			EXPECT(pt(PT_GETREGSET, pid, PT_NT_PRSTATUS,
				  (long)&iov), 0);
			CHECK(iov.len > 0 && iov.len < sizeof(regs));
		}
		else if (info.op == PT_INFO_EXIT && saw_entry && !saw_exit)
		{
			EXPECT(info.u.exit.rval, S0(SYS_getpid));
			EXPECT(info.u.exit.is_error, 0);
			saw_exit = 1;
		}
	}
	CHECK(saw_entry && saw_exit);
	CHECK(RT_EXITED(status));
	EXPECT(RT_EXITCODE(status), 0);
	return CONF_PASS;
}

/*
 * An unknown number stops like any call: entry, then an exit with ENOSYS
 * (Linux syscall_trace_enter() runs before the number is checked).
 */
int ptrace_syscall_stops_unknown(void)
{
	struct pt_syscall_info info;
	int saw_entry = 0;
	int saw_exit = 0;
	int status = 0;
	long pid = traced_child(call_unknown);
	int i;

	CHECK(pid > 0);
	EXPECT(next_stop(pid, &status), SIGSTOP);
	EXPECT(pt(PT_SETOPTIONS, pid, 0, PT_O_TRACESYSGOOD), 0);
	for (i = 0; i < SYSCALL_STOPS_MAX; i++)
	{
		EXPECT(pt(PT_SYSCALL, pid, 0, 0), 0);
		EXPECT(conf_child_status(pid, &status, WAIT_MS), pid);
		if (!PT_STOPPED(status))
			break;
		CHECK(pt(PT_GET_SYSCALL_INFO, pid, sizeof(info),
			 (long)&info) > 0);
		if (info.op == PT_INFO_ENTRY && info.u.entry.nr == UNKNOWN_NR)
			saw_entry = 1;
		else if (info.op == PT_INFO_EXIT && saw_entry && !saw_exit)
		{
			EXPECT(info.u.exit.rval, -ENOSYS);
			EXPECT(info.u.exit.is_error, 1);
			saw_exit = 1;
		}
	}
	CHECK(saw_entry && saw_exit);
	CHECK(RT_EXITED(status));
	EXPECT(RT_EXITCODE(status), 0);
	return CONF_PASS;
}

/* PEEKDATA reads a word of the stopped tracee, POKEDATA writes one. */
int ptrace_peek_poke(void)
{
	long word = 0;
	int status = 0;
	long pid = traced_child(exit_word);

	CHECK(pid > 0);
	EXPECT(next_stop(pid, &status), SIGSTOP);
	EXPECT(pt(PT_PEEKDATA, pid, (long)&g_word, (long)&word), 0);
	EXPECT(word, PEEK_WORD);
	EXPECT(pt(PT_POKEDATA, pid, (long)&g_word, POKE_WORD), 0);
	EXPECT(pt(PT_CONT, pid, 0, 0), 0);
	EXPECT(conf_child_status(pid, &status, WAIT_MS), pid);
	CHECK(RT_EXITED(status));
	EXPECT(RT_EXITCODE(status), POKE_WORD);
	return CONF_PASS;
}

/*
 * PTRACE_ATTACH stops the task with SIGSTOP; a task has one tracer, never
 * itself; requests need it stopped; DETACH lets it run on.
 */
int ptrace_attach_detach(void)
{
	int status = 0;
	long pid = rt_fork();

	CHECK(pid >= 0);
	if (pid == 0)
		sleep_forever();
	EXPECT_ERR(pt(PT_CONT, pid, 0, 0), ESRCH);
	EXPECT_ERR(pt(PT_ATTACH, S0(SYS_getpid), 0, 0), EPERM);
	EXPECT(pt(PT_ATTACH, pid, 0, 0), 0);
	EXPECT_ERR(pt(PT_ATTACH, pid, 0, 0), EPERM);
	EXPECT(next_stop(pid, &status), SIGSTOP);
	EXPECT(pt(PT_DETACH, pid, 0, 0), 0);
	EXPECT_ERR(pt(PT_CONT, pid, 0, 0), ESRCH);
	rt_sleep_ms(20);
	EXPECT(rt_wait(pid, &status, WNOHANG), 0);
	EXPECT(S2(SYS_kill, pid, SIGKILL), 0);
	EXPECT(conf_child_status(pid, &status, WAIT_MS), pid);
	CHECK(RT_SIGNALED(status));
	EXPECT(RT_TERMSIG(status), SIGKILL);
	return CONF_PASS;
}

/* PTRACE_SEIZE traces without stopping: the tracee is not stopped yet. */
int ptrace_seize_runs(void)
{
	int status = 0;
	long pid = rt_fork();

	CHECK(pid >= 0);
	if (pid == 0)
		sleep_forever();
	EXPECT_ERR(pt(PT_SEIZE, pid, 0, PT_O_INVALID), EIO);
	EXPECT(pt(PT_SEIZE, pid, 0, PT_O_TRACESYSGOOD), 0);
	rt_sleep_ms(20);
	EXPECT(rt_wait(pid, &status, WNOHANG), 0);
	EXPECT_ERR(pt(PT_CONT, pid, 0, 0), ESRCH);
	EXPECT(S2(SYS_kill, pid, SIGKILL), 0);
	EXPECT(conf_child_status(pid, &status, WAIT_MS), pid);
	CHECK(RT_SIGNALED(status));
	return CONF_PASS;
}

/*
 * execve(2) of a tracee stops with PTRACE_EVENT_EXEC under
 * PTRACE_O_TRACEEXEC, the event message being its pid.
 */
int ptrace_exec_event(void)
{
	unsigned long msg = 0;
	int status = 0;
	long pid = traced_child(exec_exit_five);

	CHECK(pid > 0);
	EXPECT(next_stop(pid, &status), SIGSTOP);
	EXPECT(pt(PT_SETOPTIONS, pid, 0, PT_O_TRACEEXEC), 0);
	EXPECT(pt(PT_CONT, pid, 0, 0), 0);
	EXPECT(conf_child_status(pid, &status, WAIT_MS), pid);
	CHECK(PT_STOPPED(status));
	EXPECT(PT_EVENT(status), SIGTRAP | (PT_EVENT_EXEC << 8));
	EXPECT(pt(PT_GETEVENTMSG, pid, 0, (long)&msg), 0);
	EXPECT((long)msg, pid);
	EXPECT(pt(PT_CONT, pid, 0, 0), 0);
	EXPECT(conf_child_status(pid, &status, WAIT_MS), pid);
	CHECK(RT_EXITED(status));
	EXPECT(RT_EXITCODE(status), 5);
	return CONF_PASS;
}

/* Without PTRACE_O_TRACEEXEC a traced execve(2) is followed by SIGTRAP. */
int ptrace_exec_sigtrap(void)
{
	int status = 0;
	long pid = traced_child(exec_exit_five);

	CHECK(pid > 0);
	EXPECT(next_stop(pid, &status), SIGSTOP);
	EXPECT(pt(PT_CONT, pid, 0, 0), 0);
	EXPECT(next_stop(pid, &status), SIGTRAP);
	EXPECT(pt(PT_CONT, pid, 0, 0), 0);
	EXPECT(conf_child_status(pid, &status, WAIT_MS), pid);
	CHECK(RT_EXITED(status));
	EXPECT(RT_EXITCODE(status), 5);
	return CONF_PASS;
}

/*
 * Run @pid to its end, passing on the signals it stops for (the SIGCHLD of
 * its own child). 0 with its exit status, or -1.
 */
static int run_to_exit(long pid, int *status)
{
	int i;

	for (i = 0; i < 8; i++)
	{
		if (conf_child_status(pid, status, WAIT_MS) != pid)
			return -1;
		if (!PT_STOPPED(*status))
			return 0;
		if (pt(PT_CONT, pid, 0, PT_STOPSIG(*status)) != 0)
			return -1;
	}
	return -1;
}

/*
 * The event stop of @pid for its new child, which this returns: stopped
 * by @code too (SIGSTOP, or PTRACE_EVENT_STOP when seized).
 */
static long new_child_stops(long pid, int event, int code)
{
	unsigned long msg = 0;
	int status = 0;

	if (conf_child_status(pid, &status, WAIT_MS) != pid ||
	    !PT_STOPPED(status) ||
	    PT_EVENT(status) != (SIGTRAP | (event << 8)) ||
	    pt(PT_GETEVENTMSG, pid, 0, (long)&msg) != 0 || msg == 0)
		return -1;
	if (conf_child_status((long)msg, &status, WAIT_MS) != (long)msg ||
	    !PT_STOPPED(status) || PT_EVENT(status) != code)
		return -1;
	return (long)msg;
}

/*
 * PTRACE_O_TRACEFORK: the tracee stops with PTRACE_EVENT_FORK, its child
 * is traced too and starts stopped by SIGSTOP. Let go, it runs as usual.
 */
int ptrace_fork_event(void)
{
	int status = 0;
	long pid = traced_child(fork_reap_nine);
	long child;

	CHECK(pid > 0);
	EXPECT(next_stop(pid, &status), SIGSTOP);
	EXPECT(pt(PT_SETOPTIONS, pid, 0, PT_O_TRACEFORK), 0);
	EXPECT(pt(PT_CONT, pid, 0, 0), 0);
	OK(child, new_child_stops(pid, PT_EVENT_FORK, SIGSTOP));
	EXPECT(pt(PT_DETACH, child, 0, 0), 0);
	EXPECT(pt(PT_CONT, pid, 0, 0), 0);
	EXPECT(run_to_exit(pid, &status), 0);
	CHECK(RT_EXITED(status));
	EXPECT(RT_EXITCODE(status), 6);
	return CONF_PASS;
}

/* A seized tracee's new child starts in a PTRACE_EVENT_STOP. */
int ptrace_seize_fork(void)
{
	int status = 0;
	long child;
	long pid;

	EXPECT(S2(SYS_pipe2, g_go, 0), 0);
	pid = rt_fork();
	CHECK(pid >= 0);
	if (pid == 0)
		wait_go_fork();
	EXPECT(pt(PT_SEIZE, pid, 0, PT_O_TRACEFORK), 0);
	EXPECT(S3(SYS_write, g_go[1], "g", 1), 1);
	OK(child, new_child_stops(pid, PT_EVENT_FORK,
				  SIGTRAP | (PT_EVENT_STOP << 8)));
	EXPECT(pt(PT_DETACH, child, 0, 0), 0);
	EXPECT(pt(PT_CONT, pid, 0, 0), 0);
	EXPECT(run_to_exit(pid, &status), 0);
	CHECK(RT_EXITED(status));
	EXPECT(RT_EXITCODE(status), 6);
	(void)S1(SYS_close, g_go[0]);
	(void)S1(SYS_close, g_go[1]);
	return CONF_PASS;
}

/*
 * PTRACE_O_TRACEVFORK and PTRACE_O_TRACEVFORKDONE: a stop when the vfork
 * child is made and another when it has let the memory go.
 */
int ptrace_vfork_events(void)
{
	unsigned long msg = 0;
	int status = 0;
	long pid = traced_child(vfork_exit_four);
	long child;

	CHECK(pid > 0);
	EXPECT(next_stop(pid, &status), SIGSTOP);
	EXPECT(pt(PT_SETOPTIONS, pid, 0,
		  PT_O_TRACEVFORK | PT_O_TRACEVFORKDONE), 0);
	EXPECT(pt(PT_CONT, pid, 0, 0), 0);
	OK(child, new_child_stops(pid, PT_EVENT_VFORK, SIGSTOP));
	EXPECT(pt(PT_CONT, pid, 0, 0), 0);
	EXPECT(pt(PT_DETACH, child, 0, 0), 0);
	EXPECT(conf_child_status(pid, &status, WAIT_MS), pid);
	CHECK(PT_STOPPED(status));
	EXPECT(PT_EVENT(status), SIGTRAP | (PT_EVENT_VFORK_DONE << 8));
	EXPECT(pt(PT_GETEVENTMSG, pid, 0, (long)&msg), 0);
	EXPECT((long)msg, child);
	EXPECT(pt(PT_CONT, pid, 0, 0), 0);
	EXPECT(run_to_exit(pid, &status), 0);
	CHECK(RT_EXITED(status));
	EXPECT(RT_EXITCODE(status), 4);
	return CONF_PASS;
}

/*
 * A clone(2) whose exit signal is not SIGCHLD is a PTRACE_EVENT_CLONE;
 * PTRACE_O_TRACEFORK does not follow it.
 */
int ptrace_clone_event(void)
{
	int status = 0;
	long pid = traced_child(clone_reap_nine);
	long child;

	CHECK(pid > 0);
	EXPECT(next_stop(pid, &status), SIGSTOP);
	EXPECT(pt(PT_SETOPTIONS, pid, 0, PT_O_TRACEFORK | PT_O_TRACECLONE),
	       0);
	EXPECT(pt(PT_CONT, pid, 0, 0), 0);
	OK(child, new_child_stops(pid, PT_EVENT_CLONE, SIGSTOP));
	EXPECT(pt(PT_DETACH, child, 0, 0), 0);
	EXPECT(pt(PT_CONT, pid, 0, 0), 0);
	EXPECT(run_to_exit(pid, &status), 0);
	CHECK(RT_EXITED(status));
	EXPECT(RT_EXITCODE(status), 6);
	return CONF_PASS;
}

static int exit_five_thread(void *arg)
{
	(void)arg;
	return 5;
}

/* A thread that ends with 5; exit 7 once the tracer writes to g_go. */
static void thread_then_go(void)
{
	static char stack[8192] __attribute__((aligned(16)));

	if (rt_clone_fn(PT_THREAD_FLAGS, stack + sizeof(stack),
			exit_five_thread, 0) < 0)
		rt_exit(100);
	read_go_exit_seven();
}

/*
 * The end of a traced thread is for its tracer to collect, as that of a
 * process, and that of its process comes after it.
 */
int ptrace_thread_exit(void)
{
	int status = 0;
	long pid;
	long tid;

	EXPECT(S2(SYS_pipe2, g_go, 0), 0);
	pid = traced_child(thread_then_go);
	CHECK(pid > 0);
	EXPECT(next_stop(pid, &status), SIGSTOP);
	EXPECT(pt(PT_SETOPTIONS, pid, 0, PT_O_TRACECLONE), 0);
	EXPECT(pt(PT_CONT, pid, 0, 0), 0);
	OK(tid, new_child_stops(pid, PT_EVENT_CLONE, SIGSTOP));
	EXPECT(pt(PT_CONT, tid, 0, 0), 0);
	EXPECT(pt(PT_CONT, pid, 0, 0), 0);
	/* It ends by itself, not with its process; it stays to be collected. */
	EXPECT(S5(SYS_waitid, P_PID, tid, 0, WEXITED | WNOWAIT | PT_WALL, 0), 0);
	EXPECT(S3(SYS_write, g_go[1], "g", 1), 1);
	rt_sleep_ms(EXIT_SETTLE_MS);
	EXPECT(rt_wait(pid, &status, WNOHANG), 0);
	EXPECT(conf_child_status(tid, &status, WAIT_MS), tid);
	EXPECT(status, 5 << 8);
	EXPECT(conf_child_status(pid, &status, WAIT_MS), pid);
	EXPECT(status, 7 << 8);
	EXPECT_ERR(rt_wait(tid, &status, WNOHANG), ECHILD);
	S1(SYS_close, g_go[0]);
	S1(SYS_close, g_go[1]);
	return CONF_PASS;
}

/* The init of a pid namespace, that leaves a traced thread uncollected. */
static int init_with_dead_tracee(void)
{
	int status = 0;
	long pid;
	long tid;

	if (S2(SYS_pipe2, g_go, 0) != 0)
		return 1;
	pid = traced_child(thread_then_go);
	if (pid < 0 || next_stop(pid, &status) != SIGSTOP ||
	    pt(PT_SETOPTIONS, pid, 0, PT_O_TRACECLONE) != 0 ||
	    pt(PT_CONT, pid, 0, 0) != 0)
		return 2;
	tid = new_child_stops(pid, PT_EVENT_CLONE, SIGSTOP);
	if (tid < 0 || pt(PT_CONT, tid, 0, 0) != 0 || pt(PT_CONT, pid, 0, 0) != 0)
		return 3;
	rt_sleep_ms(EXIT_SETTLE_MS);
	return 0;
}

/* The end of an init takes what it traced along, collected or not. */
int ptrace_init_exit(void)
{
	int status = 0;
	long pid;

	if (S0(SYS_getuid) != 0)
		return CONF_TCONF;
	OK(pid, S5(SYS_clone, PT_CLONE_NEWPID | SIGCHLD, 0, 0, 0, 0));
	if (pid == 0)
		rt_exit(init_with_dead_tracee());
	EXPECT(conf_child_status(pid, &status, WAIT_MS), pid);
	EXPECT(status, 0);
	return CONF_PASS;
}

/* Traces @pid, tells by @ready, and after a byte of @end leaves; its code. */
static int other_tracer(long pid, int ready, int end, int collect)
{
	int status = 0;
	char c;

	if (pt(PT_SEIZE, pid, 0, 0) != 0 || S3(SYS_write, ready, "r", 1) != 1 ||
	    S3(SYS_read, end, &c, 1) != 1)
		return 1;
	if (collect && (conf_child_status(pid, &status, WAIT_MS) != pid ||
			status != 7 << 8))
		return 2;
	/* Once: from here on it is its parent's. */
	return collect && rt_wait(pid, &status, WNOHANG) != -ECHILD ? 3 : 0;
}

/*
 * The end of a process that another one traces is for the tracer first; its
 * parent waits until that one collected it, or ended itself.
 */
int ptrace_exit_tracer_first(void)
{
	int ready[2];
	int end[2];
	int status = 0;
	int collect;
	long tracer;
	long pid;
	char c;

	for (collect = 0; collect < 2; collect++)
	{
		EXPECT(S2(SYS_pipe2, g_go, 0), 0);
		EXPECT(S2(SYS_pipe2, ready, 0), 0);
		EXPECT(S2(SYS_pipe2, end, 0), 0);
		OK(pid, rt_fork());
		if (pid == 0)
			read_go_exit_seven();
		OK(tracer, rt_fork());
		if (tracer == 0)
			rt_exit(other_tracer(pid, ready[1], end[0], collect));
		EXPECT(S3(SYS_read, ready[0], &c, 1), 1);
		EXPECT(S3(SYS_write, g_go[1], "g", 1), 1);
		rt_sleep_ms(EXIT_SETTLE_MS);
		EXPECT(rt_wait(pid, &status, WNOHANG), 0);
		EXPECT(S3(SYS_write, end[1], "e", 1), 1);
		EXPECT(conf_child_status(tracer, &status, WAIT_MS), tracer);
		EXPECT(status, 0);
		EXPECT(conf_child_status(pid, &status, WAIT_MS), pid);
		EXPECT(status, 7 << 8);
		S1(SYS_close, g_go[0]);
		S1(SYS_close, g_go[1]);
		S1(SYS_close, ready[0]);
		S1(SYS_close, ready[1]);
		S1(SYS_close, end[0]);
		S1(SYS_close, end[1]);
	}
	return CONF_PASS;
}

/*
 * The tracer reaches what the tracee may not write, as a debugger does:
 * a word of its code (a breakpoint's place) and read-only data. The
 * tracee gets its own copy; the tracer's code stays as it was. Pages
 * neither touched yet are read in.
 */
int ptrace_poke_text(void)
{
	long text = (long)exit_ro_word;
	long orig = *(const volatile long *)text;
	int status = 0;
	long word = 0;
	long pid = traced_child(exit_ro_word);

	CHECK(pid > 0);
	EXPECT(next_stop(pid, &status), SIGSTOP);
	EXPECT(pt(PT_PEEKDATA, pid, (long)&g_cold[512], (long)&word), 0);
	EXPECT(word, 0);
	EXPECT(pt(PT_PEEKDATA, pid, (long)&g_cold[0], (long)&word), 0);
	EXPECT(word, 77);
	EXPECT(pt(PT_POKETEXT, pid, text, ~orig), 0);
	EXPECT(pt(PT_PEEKTEXT, pid, text, (long)&word), 0);
	EXPECT(word, ~orig);
	EXPECT(*(const volatile long *)text, orig);
	EXPECT(pt(PT_POKETEXT, pid, text, orig), 0);
	EXPECT(pt(PT_POKEDATA, pid, (long)&g_ro_word, POKE_WORD), 0);
	EXPECT(g_ro_word, PEEK_WORD);
	EXPECT(pt(PT_CONT, pid, 0, 0), 0);
	EXPECT(conf_child_status(pid, &status, WAIT_MS), pid);
	CHECK(RT_EXITED(status));
	EXPECT(RT_EXITCODE(status), POKE_WORD);
	return CONF_PASS;
}

/* The first words of a siginfo_t (64-bit): signal, code, sender. */
struct pt_siginfo
{
	int signo;
	int err;
	int code;
	int pad;
	int pid;
	unsigned int uid;
	char rest[104];
};

/*
 * PTRACE_INTERRUPT stops a seized tracee, even one asleep in read(2), in a
 * PTRACE_EVENT_STOP with SIGTRAP; the read goes on once it is resumed. One
 * sent to a stopped tracee is due at its next chance.
 * PTRACE_O_TRACEEXIT stops it again on its way out, the event message
 * being the status wait(2) reports next.
 */
int ptrace_interrupt_and_exit(void)
{
	struct pt_siginfo si;
	unsigned long msg = 0;
	int status = 0;
	long pid;

	EXPECT(S2(SYS_pipe2, g_go, 0), 0);
	pid = rt_fork();
	CHECK(pid >= 0);
	if (pid == 0)
		read_go_exit_seven();
	EXPECT(pt(PT_SEIZE, pid, 0, PT_O_TRACEEXIT), 0);
	rt_sleep_ms(20);
	EXPECT(pt(PT_INTERRUPT, pid, 0, 0), 0);
	EXPECT(conf_child_status(pid, &status, WAIT_MS), pid);
	CHECK(PT_STOPPED(status));
	EXPECT(PT_EVENT(status), SIGTRAP | (PT_EVENT_STOP << 8));
	EXPECT(pt(PT_GETSIGINFO, pid, 0, (long)&si), 0);
	EXPECT(si.signo, SIGTRAP);
	EXPECT(si.code, SIGTRAP | (PT_EVENT_STOP << 8));
	/* Stopped already: another interrupt stops it again once resumed. */
	EXPECT(pt(PT_INTERRUPT, pid, 0, 0), 0);
	EXPECT(pt(PT_CONT, pid, 0, 0), 0);
	EXPECT(conf_child_status(pid, &status, WAIT_MS), pid);
	CHECK(PT_STOPPED(status));
	EXPECT(PT_EVENT(status), SIGTRAP | (PT_EVENT_STOP << 8));
	EXPECT(pt(PT_CONT, pid, 0, 0), 0);
	rt_sleep_ms(20);
	EXPECT(rt_wait(pid, &status, WNOHANG), 0);
	EXPECT(S3(SYS_write, g_go[1], "g", 1), 1);
	EXPECT(conf_child_status(pid, &status, WAIT_MS), pid);
	CHECK(PT_STOPPED(status));
	EXPECT(PT_EVENT(status), SIGTRAP | (PT_EVENT_EXIT << 8));
	EXPECT(pt(PT_GETEVENTMSG, pid, 0, (long)&msg), 0);
	EXPECT((long)msg, 7 << 8);
	EXPECT(pt(PT_CONT, pid, 0, 0), 0);
	EXPECT(conf_child_status(pid, &status, WAIT_MS), pid);
	CHECK(RT_EXITED(status));
	EXPECT(RT_EXITCODE(status), 7);
	(void)S1(SYS_close, g_go[0]);
	(void)S1(SYS_close, g_go[1]);
	return CONF_PASS;
}

/*
 * A seized tracee in its group stop reports a PTRACE_EVENT_STOP with the
 * stop signal; PTRACE_LISTEN keeps it stopped, out of other requests' and
 * wait's reach, until SIGCONT, which it reports in a new event stop before
 * the SIGCONT itself. PTRACE_INTERRUPT is for seized tracees only, and
 * PTRACE_LISTEN for event stops only.
 */
int ptrace_listen_group_stop(void)
{
	int status = 0;
	long word = 0;
	long pid = rt_fork();

	CHECK(pid >= 0);
	if (pid == 0)
		sleep_forever();
	EXPECT(pt(PT_SEIZE, pid, 0, 0), 0);
	EXPECT(S2(SYS_kill, pid, SIGSTOP), 0);
	EXPECT(next_stop(pid, &status), SIGSTOP);
	EXPECT(PT_EVENT(status), SIGSTOP);
	EXPECT_ERR(pt(PT_LISTEN, pid, 0, 0), EIO);
	EXPECT(pt(PT_CONT, pid, 0, SIGSTOP), 0);
	EXPECT(conf_child_status(pid, &status, WAIT_MS), pid);
	CHECK(PT_STOPPED(status));
	EXPECT(PT_EVENT(status), SIGSTOP | (PT_EVENT_STOP << 8));
	EXPECT(pt(PT_LISTEN, pid, 0, 0), 0);
	EXPECT_ERR(pt(PT_PEEKDATA, pid, (long)&word, 0), ESRCH);
	rt_sleep_ms(20);
	EXPECT(rt_wait(pid, &status, WNOHANG), 0);
	EXPECT(S2(SYS_kill, pid, SIGCONT), 0);
	EXPECT(conf_child_status(pid, &status, WAIT_MS), pid);
	CHECK(PT_STOPPED(status));
	EXPECT(PT_EVENT(status), SIGTRAP | (PT_EVENT_STOP << 8));
	EXPECT(pt(PT_CONT, pid, 0, 0), 0);
	EXPECT(next_stop(pid, &status), SIGCONT);
	EXPECT(pt(PT_CONT, pid, 0, 0), 0);
	EXPECT(S2(SYS_kill, pid, SIGKILL), 0);
	EXPECT(conf_child_status(pid, &status, WAIT_MS), pid);
	CHECK(RT_SIGNALED(status));

	/* A legacy tracee: no interrupt. */
	pid = traced_child(sleep_forever);
	CHECK(pid > 0);
	EXPECT(next_stop(pid, &status), SIGSTOP);
	EXPECT_ERR(pt(PT_INTERRUPT, pid, 0, 0), EIO);
	EXPECT(S2(SYS_kill, pid, SIGKILL), 0);
	EXPECT(run_to_exit(pid, &status), 0);
	CHECK(RT_SIGNALED(status));
	return CONF_PASS;
}

/*
 * Under PTRACE_SYSCALL a call's entry stop is followed by its exit stop:
 * a signal that comes meanwhile waits for the exit (Linux delivers it on
 * the way back to user mode). A tracer keeps track of where its tracee is
 * by that alternation alone.
 */
int ptrace_syscall_stops_with_signals(void)
{
	struct pt_syscall_info info;
	int in_call = 0;
	int signals = 0;
	int status = 0;
	int sig = 0;
	long pid = traced_child(calls_under_alarms);
	int i;

	CHECK(pid > 0);
	EXPECT(next_stop(pid, &status), SIGSTOP);
	EXPECT(pt(PT_SETOPTIONS, pid, 0, PT_O_TRACESYSGOOD), 0);
	for (i = 0; i < ALARM_STOPS_MAX; i++)
	{
		EXPECT(pt(PT_SYSCALL, pid, 0, sig), 0);
		sig = 0;
		/* Blocking: thousands of stops; the case's timeout bounds it. */
		EXPECT(rt_wait(pid, &status, 0), pid);
		if (!PT_STOPPED(status))
			break;
		if (PT_STOPSIG(status) != (SIGTRAP | 0x80))
		{
			/* A signal-delivery stop: never inside a call. */
			EXPECT(PT_STOPSIG(status), SIGALRM);
			EXPECT(in_call, 0);
			sig = SIGALRM;
			signals++;
			continue;
		}
		CHECK(pt(PT_GET_SYSCALL_INFO, pid, sizeof(info),
			 (long)&info) > 0);
		EXPECT(info.op, in_call ? PT_INFO_EXIT : PT_INFO_ENTRY);
		in_call = !in_call;
	}
	CHECK(RT_EXITED(status));
	EXPECT(RT_EXITCODE(status), 0);
	rt_diag("signals", signals);
	CHECK(signals > 0);
	return CONF_PASS;
}

/*
 * The same alternation when another process ends the wait: each ppoll(2)
 * a write to its pipe wakes stops at its exit before the next call's
 * entry.
 */
int ptrace_syscall_stops_woken(void)
{
	struct pt_syscall_info info;
	int in_call = 0;
	int status = 0;
	long writer;
	long pid;
	int i;

	EXPECT(S2(SYS_pipe2, g_go, 0), 0);
	pid = traced_child(poll_wakes);
	CHECK(pid > 0);
	EXPECT(next_stop(pid, &status), SIGSTOP);
	writer = rt_fork();
	CHECK(writer >= 0);
	if (writer == 0)
	{
		for (i = 0; i < WAKE_COUNT; i++)
		{
			rt_sleep_ms(1);
			if (S3(SYS_write, g_go[1], "w", 1) != 1)
				rt_exit(1);
		}
		rt_exit(0);
	}
	EXPECT(pt(PT_SETOPTIONS, pid, 0, PT_O_TRACESYSGOOD), 0);
	for (i = 0; i < ALARM_STOPS_MAX; i++)
	{
		EXPECT(pt(PT_SYSCALL, pid, 0, 0), 0);
		/* Blocking: thousands of stops; the case's timeout bounds it. */
		EXPECT(rt_wait(pid, &status, 0), pid);
		if (!PT_STOPPED(status))
			break;
		EXPECT(PT_STOPSIG(status), SIGTRAP | 0x80);
		CHECK(pt(PT_GET_SYSCALL_INFO, pid, sizeof(info),
			 (long)&info) > 0);
		EXPECT(info.op, in_call ? PT_INFO_EXIT : PT_INFO_ENTRY);
		in_call = !in_call;
	}
	CHECK(RT_EXITED(status));
	EXPECT(RT_EXITCODE(status), 0);
	EXPECT(conf_child_status(writer, &status, WAIT_MS), writer);
	(void)S1(SYS_close, g_go[0]);
	(void)S1(SYS_close, g_go[1]);
	return CONF_PASS;
}

/*
 * A tracer that waits for many tracees in syscall stops while its own
 * threads fork, map, write and unmap memory in its address space: every
 * status wait4(2) stores is the one the kernel meant, Linux's encoding for
 * the tracee it names. The status lands on the waiting thread's stack,
 * which each fork of another thread makes copy-on-write again, so the
 * store races copy-on-write breaks and page-table changes on other CPUs.
 */

struct stress_report
{
	volatile int stop;
	volatile int bad_status;
	volatile int bad_pid;
	volatile int reason;
	volatile long stops;
};

static struct stress_report *g_stress;

static void stress_tracee(void)
{
	int i;

	for (i = 0; i < STRESS_CALLS && !g_stress->stop; i++)
		(void)S0(SYS_getppid);
	rt_exit(10 + (int)(S0(SYS_getpid) % 100));
}

static int stress_churn(void *arg)
{
	volatile char *page;
	long pid;
	int n = 0;

	(void)arg;
	while (!g_stress->stop)
	{
		page = (volatile char *)S6(SYS_mmap, 0, 4 * RT_PAGE,
					   PROT_READ | PROT_WRITE,
					   MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
		if ((long)page < 0)
			continue;
		page[0] = (char)n;
		page[RT_PAGE * 3] = (char)n;
		(void)S3(SYS_mprotect, (long)page, RT_PAGE, PROT_READ);
		/* Every private page of the tracer, its stack too, is COW now. */
		pid = rt_fork();
		if (pid == 0)
			rt_exit(0);
		(void)S2(SYS_munmap, (long)page, 4 * RT_PAGE);
		n++;
	}
	return 0;
}

static void stress_fail(int reason, long pid, int status)
{
	g_stress->reason = reason;
	g_stress->bad_pid = (int)pid;
	g_stress->bad_status = status;
	g_stress->stop = 1;
	S1(SYS_exit_group, 3);
}

static void stress_tracer(void)
{
	static char stacks[STRESS_CHURN][16384] __attribute__((aligned(16)));
	long pids[STRESS_TRACEES];
	int live = STRESS_TRACEES;
	long wind_down;
	long end;
	int i;

	for (i = 0; i < STRESS_TRACEES; i++)
	{
		volatile int status = 0;

		pids[i] = traced_child(stress_tracee);
		if (pids[i] < 0 ||
		    S4(SYS_wait4, pids[i], &status, PT_WALL, 0) != pids[i] ||
		    status != ((SIGSTOP << 8) | 0x7f) ||
		    pt(PT_SETOPTIONS, pids[i], 0, PT_O_TRACESYSGOOD) != 0 ||
		    pt(PT_SYSCALL, pids[i], 0, 0) != 0)
			stress_fail(1, pids[i], status);
	}
	for (i = 0; i < STRESS_CHURN; i++)
	{
		if (rt_clone_fn(0x00010f00UL, stacks[i] + sizeof(stacks[i]),
				stress_churn, 0) < 0)
			stress_fail(2, 0, 0);
	}
	wind_down = rt_now_ms() + STRESS_RUN_MS;
	end = rt_now_ms() + STRESS_MS;
	while (live > 0)
	{
		volatile int status = 0;
		long pid = S4(SYS_wait4, -1, &status, PT_WALL, 0);
		int s = status;
		int t;

		if (rt_now_ms() > wind_down)
			g_stress->stop = 1;
		if (rt_now_ms() > end)
			stress_fail(3, pid, s);
		if (pid < 0)
			stress_fail(4, pid, s);
		for (t = 0; t < STRESS_TRACEES && pids[t] != pid; t++)
			;
		if (t == STRESS_TRACEES)
		{
			/* A churn thread's child: it only exits 0. */
			if (s != 0)
				stress_fail(5, pid, s);
			continue;
		}
		if (PT_STOPPED(s))
		{
			if (s != (((SIGTRAP | 0x80) << 8) | 0x7f))
				stress_fail(6, pid, s);
			g_stress->stops++;
			if (pt(PT_SYSCALL, pid, 0, 0) != 0)
				stress_fail(7, pid, s);
			continue;
		}
		if (s != ((10 + (int)(pid % 100)) << 8))
			stress_fail(8, pid, s);
		/* Reaped: the pid may come back for a churn child (pid_max wraps). */
		pids[t] = 0;
		live--;
	}
	g_stress->stop = 1;
	S1(SYS_exit_group, 0);
}

int ptrace_wait_smp_stress(void)
{
	int status = 0;
	long pid;

	g_stress = (struct stress_report *)S6(SYS_mmap, 0, RT_PAGE,
					      PROT_READ | PROT_WRITE,
					      MAP_SHARED | MAP_ANONYMOUS, -1, 0);
	CHECK((long)g_stress > 0);
	rt_fill(g_stress, 0, sizeof(*g_stress));
	OK(pid, rt_fork());
	if (pid == 0)
		stress_tracer();
	EXPECT(conf_child_status(pid, &status, STRESS_MS + WAIT_MS), pid);
	if (status != 0)
	{
		rt_diag("bad_pid", g_stress->bad_pid);
		rt_diag("bad_status", g_stress->bad_status);
		EXPECT(g_stress->reason, 0);
		EXPECT(g_stress->bad_pid, 0);
		EXPECT(g_stress->bad_status, 0);
	}
	EXPECT(status, 0);
	/* Every tracee went through at least one entry and exit stop. */
	CHECK(g_stress->stops >= 2L * STRESS_TRACEES);
	(void)S2(SYS_munmap, (long)g_stress, RT_PAGE);
	return CONF_PASS;
}

long conf_change_call(long pid, long nr, long result)
{
	unsigned long regs[64];
	struct pt_iovec iov = { regs, sizeof(regs) };
	long r = pt(PT_GETREGSET, pid, PT_NT_PRSTATUS, (long)&iov);

	if (r != 0)
		return r;
	if (nr == -1)
		regs[REG_RESULT] = (unsigned long)result;
#if defined(__x86_64__)
	regs[REG_CALL] = (unsigned long)nr;
	return pt(PT_SETREGSET, pid, PT_NT_PRSTATUS, (long)&iov);
#else
	r = pt(PT_SETREGSET, pid, PT_NT_PRSTATUS, (long)&iov);
	if (r == 0)
	{
		int number = (int)nr;

		iov.base = &number;
		iov.len = sizeof(number);
		r = pt(PT_SETREGSET, pid, PT_NT_ARM_SYSTEM_CALL, (long)&iov);
	}
	return r;
#endif
}

/* getppid(2), and what it leaves in the register of the number. */
static long getppid_and_number(long *number)
{
#if defined(__aarch64__)
	register long x8 __asm__("x8") = SYS_getppid;
	register long x0 __asm__("x0") = 0;

	__asm__ volatile("svc #0" : "+r"(x0), "+r"(x8) : : "memory");
	*number = x8;
	return x0;
#else
	*number = SYS_getppid;
	return S0(SYS_getppid);
#endif
}

static void changed_calls(void)
{
	long number;

	if (getppid_and_number(&number) != 4242 || number != SYS_getppid)
		rt_exit(1);
	if (getppid_and_number(&number) != S0(SYS_getpid) ||
	    number != SYS_getppid)
		rt_exit(2);
	rt_exit(0);
}

/*
 * At the entry of a call its tracer makes it none, with a result of its own,
 * or another one; the program keeps the register it had the number in.
 */
int ptrace_change_call(void)
{
	int status = 0;
	int step;
	long pid = traced_child(changed_calls);

	CHECK(pid > 0);
	EXPECT(next_stop(pid, &status), SIGSTOP);
	EXPECT(pt(PT_SETOPTIONS, pid, 0, PT_O_TRACESYSGOOD), 0);
	/* The two calls, in and out. */
	for (step = 0; step < 4; step++)
	{
		EXPECT(pt(PT_SYSCALL, pid, 0, 0), 0);
		EXPECT(next_stop(pid, &status), SIGTRAP | 0x80);
		if (step == 0)
			EXPECT(conf_change_call(pid, -1, 4242), 0);
		else if (step == 2)
			EXPECT(conf_change_call(pid, SYS_getpid, 0), 0);
	}
	EXPECT(pt(PT_CONT, pid, 0, 0), 0);
	EXPECT(conf_child_status(pid, &status, WAIT_MS), pid);
	EXPECT(status, 0);
	return CONF_PASS;
}
