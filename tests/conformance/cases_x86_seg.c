/* SPDX-License-Identifier: GPL-3.0-only */
/**
 * IR0 Kernel — Conformance suite
 * Copyright (C) 2026  Iván Rodriguez
 *
 * File: cases_x86_seg.c
 * Description: 32-bit code in a 64-bit process of x86-64, as Wine's WoW64
 *              runs it: the Linux selectors, modify_ldt(2), what faults,
 *              signals and ptrace(2) do there, and hostile selectors.
 *              Other ISAs have none of it and report TCONF.
 */

#include "conf.h"

#if defined(__x86_64__)

#include <elf.h>
#include <fcntl.h>
#include <sched.h>
#include <signal.h>
#include <stdint.h>
#include <sys/mman.h>
#include <sys/resource.h>
#include <sys/time.h>
#include <time.h>
#include <ucontext.h>

/* <asm/ldt.h> */
#define LDT_ENTRIES 8192
#define MODIFY_LDT_CONTENTS_DATA 0
#define MODIFY_LDT_CONTENTS_CODE 2

struct user_desc
{
	unsigned int entry_number;
	unsigned int base_addr;
	unsigned int limit;
	unsigned int seg_32bit : 1;
	unsigned int contents : 2;
	unsigned int read_exec_only : 1;
	unsigned int limit_in_pages : 1;
	unsigned int seg_not_present : 1;
	unsigned int useable : 1;
	unsigned int lm : 1;
};

/* Linux arch/x86/include/asm/segment.h. */
#define SEL_USER32_CS 0x23
#define SEL_USER_DS 0x2b
#define SEL_USER_CS 0x33
/* What fn32_selectors() returns on the flat segments. */
#define SELECTORS32 ((long)SEL_USER_DS << 16 | SEL_USER32_CS)
#define LDT_SEL(n) ((unsigned int)(n) << 3 | 7)
#define TLS_SEL(n) ((unsigned int)(n) << 3 | 3)

/* <asm/unistd_32.h>, and a number no call has. */
#define IA32_NR_set_thread_area 243
#define IA32_NR_get_thread_area 244
#define NO_IA32_NR 0x7ffffff0U

#define ARCH_SET_GS_ 0x1001
#define ARCH_SET_FS_ 0x1002
#define ARCH_GET_FS_ 0x1003
#define ARCH_GET_GS_ 0x1004

#define UC_SIGCONTEXT_SS_ 0x2UL
#define UC_STRICT_RESTORE_SS_ 0x4UL
/* gregs[REG_CSGSFS]: cs, gs, fs, ss. */
#define GREG_CSGSFS 18

#define EFL_TF 0x100UL
#define EFL_IOPL 0x3000UL
#define EFL_NT 0x4000UL
#define EFL_VM 0x20000UL
#define EFL_AC 0x40000UL

#define STACK32 8192
#define SPIN_MS 200
#define SPINNERS 12
#define WAIT_MS 5000L
/* modify_ldt(2) returns an int: errors are not sign-extended. */
#define ERR32(e) ((long)(uint32_t)-(e))

struct stack32
{
	unsigned char bytes[STACK32] __attribute__((aligned(16)));
};

static struct stack32 g_stack[2];
static struct stack32 g_altstack;
static unsigned int g_segdata[2][4] __attribute__((aligned(16)));

volatile unsigned int seg_stop;
volatile unsigned int seg_loops;

/*
 * seg_call32(fn, cs, stack top): run 32-bit code at @fn, that does not
 * return but jumps to seg_ret64 with its result in eax and esp as it found
 * it. All of it is below 4 GiB: the suite links there.
 */
long seg_call32(unsigned int fn, unsigned int cs, unsigned int stack);
extern char fn32_selectors[], fn32_spin[], fn32_ud2[], fn32_int80[];
extern char fn32_syscall[], fn32_sysenter[], fn32_into[], fn32_getfs[];
extern char fn32_watch_ds[], fn32_ud2_after[], fn32_int3[];

__asm__(".text\n"
	".globl seg_call32\n"
	"seg_call32:\n"
	"	push %rbx\n	push %rbp\n	push %r12\n	push %r13\n"
	"	push %r14\n	push %r15\n"
	"	mov %edx, %edx\n"
	"	mov %rsp, -8(%rdx)\n"
	"	lea -32(%rdx), %rsp\n"
	"	mov %esi, %esi\n	mov %edi, %edi\n"
	"	push %rsi\n	push %rdi\n"
	"	lretq\n"
	"seg_ret64:\n"
	"	mov 24(%rsp), %rsp\n"
	"	mov %eax, %eax\n"
	"	pop %r15\n	pop %r14\n	pop %r13\n	pop %r12\n"
	"	pop %rbp\n	pop %rbx\n"
	"	ret\n"
	".code32\n"
	/* ss << 16 | cs, by way of the stack. */
	"fn32_selectors:\n"
	"	push %ss\n	pop %eax\n	shl $16, %eax\n"
	"	push %cs\n	pop %ecx\n	mov %cx, %ax\n"
	"	ljmp $0x33, $seg_ret64\n"
	/* Until seg_stop: 0, or the line of what changed under it. */
	/* A 64-bit program starts with a null DS, that 32-bit code cannot use. */
	"fn32_spin:\n"
	"	push %ss\n	pop %ds\n"
	"	mov $0x11111111, %ebx\n	mov $0x22222222, %esi\n"
	"	mov $0x33333333, %edi\n	mov %esp, %ebp\n"
	"1:	mov %cs, %ecx\n	cmp $0x23, %cx\n	mov $1, %eax\n	jne 2f\n"
	"	mov %ss, %ecx\n	cmp $0x2b, %cx\n	mov $2, %eax\n	jne 2f\n"
	"	cmp $0x11111111, %ebx\n	mov $3, %eax\n	jne 2f\n"
	"	cmp $0x22222222, %esi\n	mov $4, %eax\n	jne 2f\n"
	"	cmp $0x33333333, %edi\n	mov $5, %eax\n	jne 2f\n"
	"	cmp %esp, %ebp\n	mov $6, %eax\n	jne 2f\n"
	"	push %ebx\n	pop %edx\n"
	"	cmp %edx, %ebx\n	mov $7, %eax\n	jne 2f\n"
	"	lock incl seg_loops\n"
	"	cmpl $0, seg_stop\n	je 1b\n"
	"	xor %eax, %eax\n"
	"2:	ljmp $0x33, $seg_ret64\n"
	"fn32_ud2:\n"
	"	ud2\n"
	"fn32_ud2_after:\n"
	"	push %cs\n	pop %eax\n"
	"	ljmp $0x33, $seg_ret64\n"
	"fn32_int3:\n"
	"	int3\n	push %cs\n	pop %eax\n"
	"	ljmp $0x33, $seg_ret64\n"
	/* System calls of the 32-bit ABI, three ways in: none, getpid(2). */
	"fn32_int80:\n"
	"	mov $0x7ffffff0, %eax\n	int $0x80\n"
	"	ljmp $0x33, $seg_ret64\n"
	"fn32_syscall:\n"
	"	mov $20, %eax\n	mov %esp, %ebx\n	syscall\n"
	"	cmp %esp, %ebx\n	je 1f\n	xor %eax, %eax\n"
	"1:	ljmp $0x33, $seg_ret64\n"
	"fn32_sysenter:\n"
	"	mov $20, %eax\n	mov %esp, %ebp\n	sysenter\n"
	"	ljmp $0x33, $seg_ret64\n"
	"fn32_into:\n"
	"	mov $0x7fffffff, %eax\n	add $1, %eax\n	into\n"
	"	ljmp $0x33, $seg_ret64\n"
	"fn32_getfs:\n"
	"	mov %fs:4, %eax\n"
	"	ljmp $0x33, $seg_ret64\n"
	/* Until the second word of DS (not the first) is not what it was. */
	"fn32_watch_ds:\n"
	"	mov %ds:4, %ebx\n"
	"	lock incl %ss:seg_loops\n"
	"1:	cmpl $0, %ss:seg_stop\n	jne 2f\n"
	"	mov %ds:4, %eax\n	cmp %eax, %ebx\n	je 1b\n"
	"2:	mov %ds:4, %eax\n"
	"	ljmp $0x33, $seg_ret64\n"
	".code64\n");

static unsigned int low(const void *p)
{
	return (unsigned int)(uintptr_t)p;
}

static unsigned int stack_top(int i)
{
	return low(&g_stack[i]) + STACK32;
}

/*
 * A kernel without modify_ldt(2) (IR0 hosted, that runs on another one) does
 * not keep the segments of a program either: ENOSYS, a TCONF.
 */
static long segments_supported(void)
{
	return S3(SYS_modify_ldt, 0, 0, 0);
}

static long call32(const char *fn)
{
	return seg_call32(low(fn), SEL_USER32_CS, stack_top(0));
}

#define SEG_GET(seg)                                                         \
	({                                                                   \
		unsigned short v_;                                           \
		__asm__ volatile("mov %%" #seg ", %0" : "=r"(v_));            \
		(long)v_;                                                    \
	})
#define SEG_SET(seg, sel)                                                    \
	__asm__ volatile("mov %0, %%" #seg                                    \
			 : : "r"((unsigned short)(sel)) : "memory")
#define SEG_WORD(seg, off)                                                   \
	({                                                                   \
		unsigned int v_;                                             \
		__asm__ volatile("movl %%" #seg ":%c1, %0"                    \
				 : "=r"(v_) : "i"(off));                     \
		(long)v_;                                                    \
	})

static long modify_ldt(int func, void *ptr, unsigned long n)
{
	return S3(SYS_modify_ldt, func, ptr, n);
}

/* A 32-bit data segment of 16 bytes over g_segdata[@i], in entry @nr. */
static struct user_desc data_desc(unsigned int nr, int i)
{
	struct user_desc d = { 0 };

	d.entry_number = nr;
	d.base_addr = low(g_segdata[i]);
	d.limit = 15;
	d.seg_32bit = 1;
	d.useable = 1;
	return d;
}

/* Flat 32-bit code, or data when @contents says so. */
static struct user_desc flat_desc(unsigned int nr, unsigned int contents)
{
	struct user_desc d = { 0 };

	d.entry_number = nr;
	d.limit = 0xfffff;
	d.limit_in_pages = 1;
	d.seg_32bit = 1;
	d.contents = contents;
	return d;
}

static void segdata_init(void)
{
	g_segdata[0][0] = 0xa0;
	g_segdata[0][1] = 0xa1;
	g_segdata[1][0] = 0xb0;
	g_segdata[1][1] = 0xb1;
}

/* What the last handler was told and ran on. */
static volatile struct
{
	unsigned long count;
	unsigned long sig;
	unsigned long flags;
	unsigned long csgsfs;
	unsigned long rip;
	unsigned long cs_live;
	unsigned long ss_live;
	unsigned long skip;	/* bytes to add to rip */
	unsigned long code32;	/* how many times it interrupted that */
} g_sig;

static void on_signal(int sig, siginfo_t *info, void *context)
{
	ucontext_t *uc = context;
	unsigned long *greg = (unsigned long *)uc->uc_mcontext.gregs;

	g_sig.sig = (unsigned long)sig;
	g_sig.flags = uc->uc_flags;
	g_sig.csgsfs = greg[GREG_CSGSFS];
	g_sig.rip = greg[REG_RIP];
	g_sig.cs_live = (unsigned long)SEG_GET(cs);
	g_sig.ss_live = (unsigned long)SEG_GET(ss);
	greg[REG_RIP] += g_sig.skip;
	if ((g_sig.csgsfs & 0xffff) == SEL_USER32_CS)
		g_sig.code32++;
	g_sig.count++;
}

static long catch_signal(int sig, unsigned long flags)
{
	return rt_sigaction(sig, (void (*)(int))(void *)on_signal, SA_SIGINFO | flags,
			    0);
}

static long alt_stack(void)
{
	stack_t ss = { .ss_sp = &g_altstack, .ss_size = sizeof(g_altstack) };

	return S2(SYS_sigaltstack, &ss, 0);
}

/* Run @fn(@arg) in a child: its wait status, or -1. */
static int in_child(int (*fn)(long), long arg)
{
	int status = -1;
	long pid = rt_fork();

	if (pid == 0)
		rt_exit(fn(arg));
	if (pid < 0 || conf_child_status(pid, &status, WAIT_MS) != pid)
	{
		if (pid > 0)
			S2(SYS_kill, pid, SIGKILL);
		return -1;
	}
	return status;
}

static int died_of(int status, int sig)
{
	return status != -1 && RT_SIGNALED(status) && RT_TERMSIG(status) == sig;
}

static int exited(int status, int code)
{
	return status != -1 && RT_EXITED(status) && RT_EXITCODE(status) == code;
}

static int load_gs(long sel)
{
	SEG_SET(gs, sel);
	return 0;
}

/* For the probe "x86-segments" of the runner: what exec(2) starts with. */
int x86_seg_exec_probe(void)
{
	unsigned long word = 1;

	if (SEG_GET(cs) != SEL_USER_CS || SEG_GET(ss) != SEL_USER_DS)
		return 1;
	if (SEG_GET(ds) != 0 || SEG_GET(es) != 0 || SEG_GET(gs) != 0)
		return 2;
	if (modify_ldt(0, &word, sizeof(word)) != 0)
		return 3;
	if (S2(SYS_arch_prctl, ARCH_GET_GS_, &word) != 0 || word != 0)
		return 4;
	/* No TLS descriptor either: loading its selector is a SIGSEGV. */
	if (!died_of(in_child(load_gs, TLS_SEL(12)), SIGSEGV))
		return 5;
	return 0;
}

/*
 * CS, SS and the way to 32-bit code and back, after a system call that slept
 * too: SYSRET's stack segment must be one 32-bit code can push to. AMD's
 * keeps the attributes SS had in the kernel, and those are bad ones after a
 * switch from a program an interrupt stopped: the busy one of this CPU.
 */
int x86_seg_selectors(void)
{
	struct timespec ts = { 0, 2000000 };
	unsigned long cpu = 1;
	long bad = 0;
	long busy;
	int status;
	int i;

	EXPECT(segments_supported(), 0);
	CHECK(SEG_GET(cs) == SEL_USER_CS);
	CHECK(SEG_GET(ss) == SEL_USER_DS);
	EXPECT(call32(fn32_selectors), SELECTORS32);
	for (i = 0; i < 20; i++)
	{
		S2(SYS_nanosleep, &ts, 0);
		EXPECT(call32(fn32_selectors), SELECTORS32);
	}

	EXPECT(S3(SYS_sched_setaffinity, 0, sizeof(cpu), &cpu), 0);
	busy = rt_fork();
	CHECK(busy >= 0);
	if (busy == 0)
	{
		for (;;)
			__asm__ volatile("pause");
	}
	for (i = 0; i < 50; i++)
	{
		S2(SYS_nanosleep, &ts, 0);
		if (call32(fn32_selectors) != SELECTORS32)
			bad++;
	}
	S2(SYS_kill, busy, SIGKILL);
	EXPECT(conf_child_status(busy, &status, WAIT_MS), busy);
	EXPECT(bad, 0);
	return CONF_PASS;
}

static void on_alarm_stop(int sig)
{
	(void)sig;
	seg_stop = 1;
}

static int spin_until_alarm(long unused)
{
	struct itimerval it = { { 0, 0 }, { 0, SPIN_MS * 1000 } };

	(void)unused;
	seg_stop = 0;
	if (rt_sigaction(SIGALRM, on_alarm_stop, 0, 0) != 0 ||
	    S3(SYS_setitimer, ITIMER_REAL, &it, 0) != 0)
		return 50;
	return (int)call32(fn32_spin);
}

/*
 * More tasks in 32-bit code than CPUs, so the timer switches between them,
 * with 64-bit ones among them: registers, CS and SS stay each one's.
 */
int x86_seg_preempt(void)
{
	long pid[SPINNERS];
	int status;
	int i;
	int bad = 0;

	EXPECT(segments_supported(), 0);
	for (i = 0; i < SPINNERS; i++)
	{
		pid[i] = rt_fork();
		CHECK(pid[i] >= 0);
		if (pid[i] == 0 && i % 4 == 3)
		{
			long end = rt_now_ms() + SPIN_MS;

			while (rt_now_ms() < end)
				S0(SYS_sched_yield);
			rt_exit(SEG_GET(cs) == SEL_USER_CS ? 0 : 60);
		}
		if (pid[i] == 0)
			rt_exit(spin_until_alarm(0));
	}
	for (i = 0; i < SPINNERS; i++)
	{
		if (conf_child_status(pid[i], &status, WAIT_MS) != pid[i] ||
		    !exited(status, 0))
			bad++;
	}
	EXPECT(bad, 0);
	return CONF_PASS;
}

/*
 * Timer signals on 32-bit code: the handler is 64-bit code on a good SS, its
 * frame has CS and SS, and rt_sigreturn(2) goes back to 32-bit code.
 */
int x86_seg_signal(void)
{
	struct itimerval it = { { 0, 2000 }, { 0, 2000 } };
	long end;
	int i;

	EXPECT(segments_supported(), 0);
	EXPECT(alt_stack(), 0);
	EXPECT(catch_signal(SIGALRM, SA_ONSTACK), 0);
	/* 64-bit code first. */
	EXPECT(S2(SYS_kill, S0(SYS_getpid), SIGALRM), 0);
	EXPECT(g_sig.count, 1);
	EXPECT(g_sig.csgsfs & 0xffff, SEL_USER_CS);
	EXPECT(g_sig.csgsfs >> 48, SEL_USER_DS);
	EXPECT(g_sig.flags & 6, UC_SIGCONTEXT_SS_ | UC_STRICT_RESTORE_SS_);

	i = (int)rt_fork();
	CHECK(i >= 0);
	if (i == 0)
	{
		/* Stops the spinning parent when it has had enough signals. */
		end = rt_now_ms() + SPIN_MS;
		while (rt_now_ms() < end)
			rt_sleep_ms(10);
		rt_exit((int)S2(SYS_kill, S0(SYS_getppid), SIGUSR1));
	}
	EXPECT(rt_sigaction(SIGUSR1, on_alarm_stop, SA_ONSTACK, 0), 0);
	EXPECT(S3(SYS_setitimer, ITIMER_REAL, &it, 0), 0);
	EXPECT(call32(fn32_spin), 0);
	it.it_value.tv_usec = 0;
	EXPECT(S3(SYS_setitimer, ITIMER_REAL, &it, 0), 0);
	CHECK(g_sig.code32 > 10);
	EXPECT(g_sig.cs_live, SEL_USER_CS);
	EXPECT(g_sig.ss_live, SEL_USER_DS);
	/* The last one may have found 64-bit code: ask for one that did not. */
	g_sig.skip = 2;
	EXPECT(catch_signal(SIGILL, SA_ONSTACK), 0);
	EXPECT(call32(fn32_ud2), SEL_USER32_CS);
	EXPECT(g_sig.sig, SIGILL);
	EXPECT(g_sig.csgsfs & 0xffff, SEL_USER32_CS);
	EXPECT(g_sig.csgsfs >> 48, SEL_USER_DS);
	EXPECT(g_sig.flags & 6, UC_SIGCONTEXT_SS_);
	EXPECT(g_sig.rip, low(fn32_ud2));
	/* A trap, that returns after the instruction by itself. */
	g_sig.skip = 0;
	EXPECT(catch_signal(SIGTRAP, SA_ONSTACK), 0);
	EXPECT(call32(fn32_int3), SEL_USER32_CS);
	EXPECT(g_sig.sig, SIGTRAP);
	return CONF_PASS;
}

static int run32(long fn)
{
	long r = call32((const char *)fn);

	return r == ERR32(ENOSYS) ? 38 : 1;
}

/* A system call of the 32-bit ABI from 64-bit code, as Wine makes them. */
static long int80(unsigned int nr, const void *arg)
{
	long ret;

	__asm__ volatile("int $0x80"
			 : "=a"(ret)
			 : "a"((unsigned long)nr), "b"((uintptr_t)arg)
			 : "r8", "r9", "r10", "r11", "memory", "cc");
	return ret;
}

/*
 * The ways into the kernel of 32-bit code. INT $0x80 of a number no call has
 * is ENOSYS there and in 64-bit code; the others do what no program relies
 * on, and must not harm: SYSENTER faults and SYSCALL is ENOSYS on AMD and
 * no instruction on Intel. (A Linux with IA32_EMULATION runs them.)
 */
int x86_seg_ia32_entries(void)
{
	int status;

	EXPECT(segments_supported(), 0);
	EXPECT(call32(fn32_selectors), SELECTORS32);
	EXPECT(call32(fn32_int80), ERR32(ENOSYS));
	EXPECT_ERR(int80(NO_IA32_NR, 0), ENOSYS);
	status = in_child(run32, low(fn32_sysenter));
	CHECK(died_of(status, SIGSEGV) || died_of(status, SIGILL));
	status = in_child(run32, low(fn32_syscall));
	CHECK(exited(status, 38) || died_of(status, SIGILL));
	CHECK(died_of(in_child(run32, low(fn32_into)), SIGSEGV));
	/* The 64-bit numbers have no call behind them. */
	EXPECT_ERR(S1(SYS_set_thread_area, g_segdata), ENOSYS);
	EXPECT_ERR(S1(SYS_get_thread_area, g_segdata), ENOSYS);
	return CONF_PASS;
}

/* Below 4 GiB, where a 32-bit pointer reaches. */
static struct user_desc g_desc[2];
static volatile long g_thread_result;
static struct stack32 g_thread_stack;

#define THREAD_FLAGS (CLONE_VM | CLONE_FS | CLONE_FILES | CLONE_SIGHAND | \
		      CLONE_THREAD | CLONE_SYSVSEM)

static int tls_thread(void *arg)
{
	long r;

	/* Inherited; then its own, and the other thread's is as it was. */
	(void)arg;
	r = SEG_WORD(fs, 4) == 0xa1 ? 1 : 2;
	g_desc[1] = data_desc(12, 1);
	if (int80(IA32_NR_set_thread_area, &g_desc[1]) != 0)
		r = 3;
	S0(SYS_sched_yield);
	if (SEG_WORD(fs, 4) != 0xb1)
		r = 4;
	g_thread_result = r;
	return 0;
}

/*
 * set_thread_area(2) by int $0x80, the call Wine's WoW64 sets the FS of its
 * 32-bit code with: the thread's own descriptors of the GDT.
 */
int x86_seg_tls(void)
{
	long tid;
	long pid;
	int status;
	int i;

	EXPECT(segments_supported(), 0);
	segdata_init();
	/* Refused: no such entry, 16 bits, code, not present, bad address. */
	g_desc[0] = data_desc(11, 0);
	EXPECT_ERR(int80(IA32_NR_set_thread_area, g_desc), EINVAL);
	g_desc[0].entry_number = 15;
	EXPECT_ERR(int80(IA32_NR_set_thread_area, g_desc), EINVAL);
	EXPECT_ERR(int80(IA32_NR_get_thread_area, g_desc), EINVAL);
	g_desc[0] = data_desc(12, 0);
	g_desc[0].seg_32bit = 0;
	EXPECT_ERR(int80(IA32_NR_set_thread_area, g_desc), EINVAL);
	g_desc[0] = data_desc(12, 0);
	g_desc[0].contents = MODIFY_LDT_CONTENTS_CODE;
	EXPECT_ERR(int80(IA32_NR_set_thread_area, g_desc), EINVAL);
	g_desc[0] = data_desc(12, 0);
	g_desc[0].seg_not_present = 1;
	EXPECT_ERR(int80(IA32_NR_set_thread_area, g_desc), EINVAL);
	EXPECT_ERR(int80(IA32_NR_set_thread_area, (void *)16), EFAULT);

	/* The three free ones in order, then none. */
	for (i = 0; i < 3; i++)
	{
		g_desc[0] = data_desc(~0U, 0);
		EXPECT(int80(IA32_NR_set_thread_area, g_desc), 0);
		EXPECT(g_desc[0].entry_number, 12 + i);
	}
	g_desc[0].entry_number = ~0U;
	EXPECT_ERR(int80(IA32_NR_set_thread_area, g_desc), ESRCH);
	/* A descriptor of zeros frees one. */
	g_desc[0] = (struct user_desc){ .entry_number = 13 };
	EXPECT(int80(IA32_NR_set_thread_area, g_desc), 0);

	/* What it reads back; the long mode bit is not the program's. */
	g_desc[0] = data_desc(14, 1);
	g_desc[0].lm = 1;
	EXPECT(int80(IA32_NR_set_thread_area, g_desc), 0);
	g_desc[0] = flat_desc(14, MODIFY_LDT_CONTENTS_CODE);
	EXPECT(int80(IA32_NR_get_thread_area, g_desc), 0);
	g_desc[1] = data_desc(14, 1);
	CHECK(rt_memeq(&g_desc[0], &g_desc[1], sizeof(g_desc[0])));

	SEG_SET(fs, TLS_SEL(12));
	SEG_SET(gs, TLS_SEL(14));
	EXPECT(call32(fn32_getfs), 0xa1);

	/* A forked child and a thread start with a copy of the three. */
	pid = rt_fork();
	CHECK(pid >= 0);
	if (pid == 0)
	{
		if (SEG_GET(fs) != TLS_SEL(12) || SEG_WORD(fs, 4) != 0xa1)
			rt_exit(1);
		for (i = 0; i < 200; i++)
		{
			g_desc[0] = data_desc(12, i & 1);
			if (int80(IA32_NR_set_thread_area, g_desc) != 0)
				rt_exit(2);
			S0(SYS_sched_yield);
			if (SEG_WORD(fs, 4) != ((i & 1) ? 0xb1 : 0xa1))
				rt_exit(3);
		}
		rt_exit(0);
	}
	for (i = 0; i < 200; i++)
	{
		S0(SYS_sched_yield);
		EXPECT(SEG_WORD(fs, 4), 0xa1);
		EXPECT(SEG_WORD(gs, 4), 0xb1);
	}
	EXPECT(conf_child_status(pid, &status, WAIT_MS), pid);
	EXPECT(status, 0);

	OK(tid, rt_clone_fn(THREAD_FLAGS, &g_thread_stack + 1, tls_thread, 0));
	CHECK(tid > 0);
	for (i = 0; i < 1000 && g_thread_result == 0; i++)
		rt_sleep_ms(1);
	EXPECT(g_thread_result, 1);
	EXPECT(SEG_WORD(fs, 4), 0xa1);

	/* Gone from under FS: the register no longer selects it. */
	g_desc[0] = (struct user_desc){ .entry_number = 12 };
	EXPECT(int80(IA32_NR_set_thread_area, g_desc), 0);
	EXPECT(SEG_GET(fs), 0);
	return CONF_PASS;
}

static uint64_t g_ldt[LDT_ENTRIES + 1];

int x86_ldt_calls(void)
{
	struct user_desc d;
	int i;

	/* None yet; the "default" one is 128 bytes of zeros. */
	EXPECT(modify_ldt(0, g_ldt, sizeof(g_ldt)), 0);
	g_ldt[0] = 1;
	EXPECT(modify_ldt(2, g_ldt, 1000), 128);
	EXPECT(g_ldt[0], 0);
	EXPECT(modify_ldt(3, g_ldt, 8), ERR32(ENOSYS));

	d = data_desc(3, 0);
	EXPECT(modify_ldt(0x11, &d, sizeof(d) - 1), ERR32(EINVAL));
	EXPECT(modify_ldt(0x11, (void *)RT_KERNEL_ADDR_B, sizeof(d)),
	       ERR32(EFAULT));
	d.entry_number = LDT_ENTRIES;
	EXPECT(modify_ldt(0x11, &d, sizeof(d)), ERR32(EINVAL));
	d.entry_number = 3;
	EXPECT(modify_ldt(0x11, &d, sizeof(d)), 0);

	/* Four entries, then zeros up to what was asked and no further. */
	for (i = 0; i < 8; i++)
		g_ldt[i] = ~0UL;
	EXPECT(modify_ldt(0, g_ldt, 6 * 8), 6 * 8);
	CHECK(g_ldt[0] == 0 && g_ldt[4] == 0 && g_ldt[5] == 0);
	CHECK(g_ldt[6] == ~0UL);
	/* Present, ring 3, read-write data, accessed; D and AVL set. */
	EXPECT(g_ldt[3] >> 40 & 0xff, 0xf3);
	EXPECT(g_ldt[3] >> 52 & 0xf, 5);
	EXPECT(g_ldt[3] & 0xffff, 15);
	EXPECT((g_ldt[3] >> 16 & 0xffffff) | (g_ldt[3] >> 56) << 24,
	       low(g_segdata[0]));
	EXPECT(modify_ldt(0, g_ldt, 1UL << 30), LDT_ENTRIES * 8);
	EXPECT(modify_ldt(0, (void *)RT_KERNEL_ADDR_B, 64), ERR32(EFAULT));

	/* The long mode bit is not the program's to set. */
	d = flat_desc(4, MODIFY_LDT_CONTENTS_CODE);
	d.lm = 1;
	EXPECT(modify_ldt(0x11, &d, sizeof(d)), 0);
	EXPECT(modify_ldt(0, g_ldt, 64), 64);
	EXPECT(g_ldt[4] >> 40 & 0xff, 0xfb);
	EXPECT(g_ldt[4] >> 52 & 0xf, 0xc);

	/* Conforming code only when not present, and not in the old form. */
	d = flat_desc(5, 3);
	EXPECT(modify_ldt(0x11, &d, sizeof(d)), ERR32(EINVAL));
	d.seg_not_present = 1;
	EXPECT(modify_ldt(0x11, &d, sizeof(d)), 0);
	EXPECT(modify_ldt(1, &d, sizeof(d)), ERR32(EINVAL));

	/* The old form ignores useable, and base and limit 0 clear. */
	d = data_desc(3, 0);
	EXPECT(modify_ldt(1, &d, sizeof(d)), 0);
	EXPECT(modify_ldt(0, g_ldt, 64), 64);
	EXPECT(g_ldt[3] >> 52 & 0xf, 4);
	d.base_addr = 0;
	d.limit = 0;
	EXPECT(modify_ldt(1, &d, sizeof(d)), 0);
	EXPECT(modify_ldt(0, g_ldt, 64), 64);
	EXPECT(g_ldt[3], 0);

	/* The new form clears with the empty descriptor. */
	d = flat_desc(4, 0);
	d.limit = 0;
	d.limit_in_pages = 0;
	d.seg_32bit = 0;
	d.read_exec_only = 1;
	d.seg_not_present = 1;
	EXPECT(modify_ldt(0x11, &d, sizeof(d)), 0);
	EXPECT(modify_ldt(0, g_ldt, 64), 64);
	EXPECT(g_ldt[4], 0);
	return CONF_PASS;
}

/* Segments of 16 bytes in FS, GS, DS and ES outlive switches and signals. */
int x86_ldt_segments(void)
{
	struct user_desc d;
	unsigned long base = 0;
	long pid;
	int status;
	int i;

	segdata_init();
	d = data_desc(1, 0);
	EXPECT(modify_ldt(0x11, &d, sizeof(d)), 0);
	d = data_desc(2, 1);
	EXPECT(modify_ldt(0x11, &d, sizeof(d)), 0);
	SEG_SET(fs, LDT_SEL(1));
	SEG_SET(gs, LDT_SEL(2));
	SEG_SET(ds, LDT_SEL(1));
	SEG_SET(es, SEL_USER_DS);

	/* fork(2) gives a child the registers and a copy of the table. */
	pid = rt_fork();
	CHECK(pid >= 0);
	if (pid == 0)
	{
		if (SEG_GET(fs) != LDT_SEL(1) || SEG_GET(gs) != LDT_SEL(2) ||
		    SEG_GET(ds) != LDT_SEL(1) || SEG_GET(es) != SEL_USER_DS)
			rt_exit(1);
		if (SEG_WORD(fs, 4) != 0xa1 || SEG_WORD(gs, 4) != 0xb1)
			rt_exit(2);
		d = data_desc(1, 1);
		if (modify_ldt(0x11, &d, sizeof(d)) != 0)
			rt_exit(3);
		SEG_SET(fs, LDT_SEL(1));
		rt_exit(SEG_WORD(fs, 4) == 0xb1 ? 0 : 4);
	}
	EXPECT(conf_child_status(pid, &status, WAIT_MS), pid);
	EXPECT(status, 0);

	EXPECT(catch_signal(SIGUSR1, 0), 0);
	for (i = 0; i < 50; i++)
	{
		if (i % 10 == 0)
			rt_sleep_ms(2);
		else
			S0(SYS_sched_yield);
		S2(SYS_kill, S0(SYS_getpid), SIGUSR1);
		EXPECT(SEG_GET(fs), LDT_SEL(1));
		EXPECT(SEG_GET(gs), LDT_SEL(2));
		EXPECT(SEG_GET(ds), LDT_SEL(1));
		EXPECT(SEG_GET(es), SEL_USER_DS);
		EXPECT(SEG_WORD(fs, 4), 0xa1);
		EXPECT(SEG_WORD(gs, 4), 0xb1);
	}
	EXPECT(g_sig.count, 50);
	EXPECT(call32(fn32_getfs), 0xa1);

	/* The base is the descriptor's until arch_prctl(2) sets one. */
	EXPECT(S2(SYS_arch_prctl, ARCH_GET_GS_, &base), 0);
	EXPECT(base, low(g_segdata[1]));
	EXPECT(S2(SYS_arch_prctl, ARCH_GET_FS_, &base), 0);
	EXPECT(base, low(g_segdata[0]));
	EXPECT(S2(SYS_arch_prctl, ARCH_SET_GS_, g_segdata[0]), 0);
	EXPECT(SEG_GET(gs), 0);
	EXPECT(S2(SYS_arch_prctl, ARCH_SET_FS_, g_segdata[1]), 0);
	EXPECT(SEG_GET(fs), 0);
	for (i = 0; i < 10; i++)
	{
		rt_sleep_ms(1);
		EXPECT(SEG_WORD(gs, 4), 0xa1);
		EXPECT(SEG_WORD(fs, 4), 0xb1);
	}
	return CONF_PASS;
}

/* exec(2) starts with null selectors and no LDT. */
int x86_seg_exec(void)
{
	char *argv[] = { (char *)conf_self, "--probe", "x86-segments", 0 };
	struct user_desc d = data_desc(1, 0);
	int status;
	long pid;

	EXPECT(segments_supported(), 0);
	pid = rt_fork();
	CHECK(pid >= 0);
	if (pid == 0)
	{
		if (modify_ldt(0x11, &d, sizeof(d)) != 0)
			rt_exit(100);
		g_desc[0] = data_desc(12, 0);
		if (int80(IA32_NR_set_thread_area, g_desc) != 0 ||
		    load_gs(TLS_SEL(12)) != 0)
			rt_exit(102);
		SEG_SET(gs, LDT_SEL(1));
		SEG_SET(ds, LDT_SEL(1));
		SEG_SET(es, SEL_USER_DS);
		S3(SYS_execve, conf_self, argv, 0);
		rt_exit(101);
	}
	EXPECT(conf_child_status(pid, &status, WAIT_MS), pid);
	EXPECT(status, 0);
	return CONF_PASS;
}

/* In 32-bit code on CPU 1, with DS in the LDT. */
static int ds_watcher(void *arg)
{
	unsigned long cpu = 2;

	(void)arg;
	S3(SYS_sched_setaffinity, 0, sizeof(cpu), &cpu);
	SEG_SET(ds, LDT_SEL(1));
	g_thread_result = seg_call32(low(fn32_watch_ds), SEL_USER32_CS,
				     stack_top(1));
	return 0;
}

static long wait_loops(unsigned int n)
{
	long end = rt_now_ms() + WAIT_MS;

	while (seg_loops < n)
	{
		if (rt_now_ms() > end)
			return -1;
		rt_sleep_ms(1);
	}
	return 0;
}

/*
 * Threads share the table: one that never enters the kernel by itself, on
 * another CPU, has the new descriptor in DS once modify_ldt(2) returns.
 */
int x86_ldt_shared_by_threads(void)
{
	struct user_desc d;
	unsigned long cpu = 1;
	long tid;
	long end;

	EXPECT(S3(SYS_sched_setaffinity, 0, sizeof(cpu), &cpu), 0);
	segdata_init();
	d = data_desc(1, 0);
	EXPECT(modify_ldt(0x11, &d, sizeof(d)), 0);
	OK(tid, rt_clone_fn(THREAD_FLAGS, &g_thread_stack + 1, ds_watcher, 0));
	CHECK(tid > 0);
	EXPECT(wait_loops(1), 0);
	EXPECT(g_thread_result, 0);
	d = data_desc(1, 1);
	EXPECT(modify_ldt(0x11, &d, sizeof(d)), 0);
	end = rt_now_ms() + 1000;
	while (g_thread_result == 0 && rt_now_ms() < end)
		rt_sleep_ms(1);
	seg_stop = 1;
	EXPECT(g_thread_result, 0xb1);
	return CONF_PASS;
}

static int ldt_code_runner(void *arg)
{
	unsigned long cpu = 2;

	(void)arg;
	S3(SYS_sched_setaffinity, 0, sizeof(cpu), &cpu);
	/* fn32_spin with an LDT CS stops at its first check: loop here. */
	for (;;)
	{
		if (seg_call32(low(fn32_spin), LDT_SEL(3), stack_top(1)) != 1)
			return 1;
		seg_loops++;
	}
}

/* Take the segment away: entry cleared, or marked not present. */
static int revoke_code(long absent)
{
	struct user_desc d = flat_desc(3, MODIFY_LDT_CONTENTS_CODE);
	unsigned long cpu = 1;

	S3(SYS_sched_setaffinity, 0, sizeof(cpu), &cpu);
	if (modify_ldt(0x11, &d, sizeof(d)) != 0)
		return 1;
	if (rt_clone_fn(THREAD_FLAGS, &g_thread_stack + 1, ldt_code_runner,
			0) < 0)
		return 2;
	if (wait_loops(1000) != 0)
		return 3;
	d.seg_not_present = 1;
	if (!absent)
	{
		d = (struct user_desc){ .entry_number = 3 };
		d.read_exec_only = 1;
		d.seg_not_present = 1;
	}
	if (modify_ldt(0x11, &d, sizeof(d)) != 0)
		return 4;
	rt_sleep_ms(WAIT_MS / 2);
	return 5;
}

/*
 * The code segment another thread runs in goes away: its next use, the
 * kernel's return to it included, is the process's SIGSEGV, or SIGBUS where
 * the descriptor is there and says not present.
 */
int x86_ldt_revoked_under_thread(void)
{
	int i;

	EXPECT(segments_supported(), 0);
	for (i = 0; i < 20; i++)
	{
		CHECK(died_of(in_child(revoke_code, 0), SIGSEGV));
		CHECK(died_of(in_child(revoke_code, 1), SIGBUS));
	}
	return CONF_PASS;
}

/* What the next SIGUSR1 handler puts in its frame. */
static volatile unsigned long g_new_cs, g_new_ss, g_new_rip, g_new_flags;
static volatile unsigned long g_clear_uc;

static void on_edit(int sig, siginfo_t *info, void *context)
{
	ucontext_t *uc = context;
	unsigned long *greg = (unsigned long *)uc->uc_mcontext.gregs;

	(void)sig;
	(void)info;
	greg[GREG_CSGSFS] = (greg[GREG_CSGSFS] & 0x0000ffffffff0000UL) |
			    g_new_cs | g_new_ss << 48;
	if (g_new_rip)
		greg[REG_RIP] = g_new_rip;
	greg[REG_EFL] |= g_new_flags;
	uc->uc_flags &= ~g_clear_uc;
}

static void on_segv_exit(int sig, siginfo_t *info, void *context)
{
	ucontext_t *uc = context;
	unsigned long *greg = (unsigned long *)uc->uc_mcontext.gregs;

	(void)info;
	/* The frame has the bad values, the handler good ones. */
	if (sig != SIGSEGV || SEG_GET(cs) != SEL_USER_CS)
		rt_exit(1);
	if ((greg[GREG_CSGSFS] & 0xffff) != (g_new_cs | 3) ||
	    greg[GREG_CSGSFS] >> 48 != (g_new_ss | 3))
		rt_exit(2);
	rt_exit(42);
}

/* Return from a handler to @cs, @ss, @rip, @flags; -1: nothing happened. */
static int bad_return(unsigned long cs, unsigned long ss, unsigned long rip,
		      unsigned long flags, int catch)
{
	int status;
	long pid = rt_fork();

	if (pid == 0)
	{
		g_new_cs = cs;
		g_new_ss = ss;
		g_new_rip = rip;
		g_new_flags = flags;
		if (alt_stack() != 0 ||
		    (catch && rt_sigaction(SIGSEGV,
					   (void (*)(int))(void *)on_segv_exit,
					   SA_SIGINFO | SA_ONSTACK, 0) != 0) ||
		    rt_sigaction(SIGUSR1, (void (*)(int))(void *)on_edit, SA_SIGINFO,
				 0) != 0)
			rt_exit(100);
		S2(SYS_kill, S0(SYS_getpid), SIGUSR1);
		rt_exit(7);
	}
	if (pid < 0 || conf_child_status(pid, &status, WAIT_MS) != pid)
		return -1;
	return status;
}

/*
 * rt_sigreturn(2) to selectors no program may have: the kernel's, the TSS
 * and the LDT of the GDT, past the tables, code as a stack, not present.
 * Each is a SIGSEGV with the bad value in its frame, or the death of the
 * program, and never a fault of the kernel.
 */
int x86_seg_bad_sigreturn(void)
{
	static const unsigned short bad[] = {
		0, 0x3, 0x8, 0xb, 0x10, 0x13, 0x18, 0x1b, 0x40, 0x43, 0x48,
		0x4b, 0x50, 0x53, 0x58, 0x5b, 0x60, 0x63, 0x73, 0x7b, 0x83,
		0x7, 0xf, 0x8007, 0xfffb, 0xffff,
	};
	struct user_desc d;
	unsigned int i;

	d = flat_desc(4, MODIFY_LDT_CONTENTS_CODE);
	d.seg_not_present = 1;
	EXPECT(modify_ldt(0x11, &d, sizeof(d)), 0);
	d = flat_desc(5, MODIFY_LDT_CONTENTS_DATA);
	d.seg_not_present = 1;
	EXPECT(modify_ldt(0x11, &d, sizeof(d)), 0);
	for (i = 0; i < sizeof(bad) / sizeof(bad[0]); i++)
	{
		CHECK(died_of(bad_return(bad[i], SEL_USER_DS, 0, 0, 0),
			      SIGSEGV));
		CHECK(exited(bad_return(bad[i], SEL_USER_DS, 0, 0, 1), 42));
		/* A null SS is good for 64-bit code of ring 0 to 2 only. */
		CHECK(died_of(bad_return(SEL_USER_CS, bad[i], 0, 0, 0),
			      SIGSEGV));
		CHECK(exited(bad_return(SEL_USER_CS, bad[i], 0, 0, 1), 42));
	}
	/* Not present is another fault, and another signal. */
	CHECK(died_of(bad_return(0x27, SEL_USER_DS, 0, 0, 0), SIGBUS));
	/* (SIGSEGV on a Linux with espfix, which returns to an LDT SS by it.) */
	i = (unsigned int)bad_return(SEL_USER_CS, 0x2f, 0, 0, 0);
	CHECK(died_of((int)i, SIGBUS) || died_of((int)i, SIGSEGV));
	/* Data as code, code as a stack, both of the program's own. */
	CHECK(exited(bad_return(SEL_USER_DS, SEL_USER_DS, 0, 0, 1), 42));
	CHECK(exited(bad_return(SEL_USER_CS, SEL_USER_CS, 0, 0, 1), 42));
	CHECK(exited(bad_return(SEL_USER_CS, SEL_USER32_CS, 0, 0, 1), 42));
	/* RIP: not canonical, the kernel's, and past 4 GiB in 32-bit code. */
	CHECK(exited(bad_return(SEL_USER_CS, SEL_USER_DS, RT_NONCANONICAL, 0,
				1), 42));
	CHECK(exited(bad_return(SEL_USER_CS, SEL_USER_DS, RT_KERNEL_ADDR_B, 0,
				1), 42));
	CHECK(exited(bad_return(SEL_USER32_CS, SEL_USER_DS,
				RT_KERNEL_ADDR_A, 0, 1), 42));
	/* RPL 0 of a good selector is made ring 3. */
	CHECK(exited(bad_return(0x30, 0x28, 0, 0, 0), 7));
	return CONF_PASS;
}

/* Without UC_STRICT_RESTORE_SS a bad SS becomes the flat one. */
int x86_seg_lenient_ss(void)
{
	EXPECT(segments_supported(), 0);
	g_clear_uc = UC_STRICT_RESTORE_SS_;
	CHECK(exited(bad_return(SEL_USER_CS, 0, 0, 0, 0), 7));
	CHECK(exited(bad_return(SEL_USER_CS, 0x53, 0, 0, 0), 7));
	/* But not for 32-bit code. */
	CHECK(died_of(bad_return(SEL_USER32_CS, 0x53, 0, 0, 0), SIGSEGV));
	return CONF_PASS;
}

static void nop_handler(int sig)
{
	(void)sig;
}

/* Set @flags with POPF and enter the kernel by a call and by a signal. */
static int with_flags(long flags)
{
	unsigned long f = (unsigned long)flags;
	long pid = S0(SYS_getpid);
	int i;

	if (rt_sigaction(SIGUSR1, nop_handler, 0, 0) != 0)
		return 1;
	for (i = 0; i < 50; i++)
	{
		long ret;

		__asm__ volatile("lea -128(%%rsp), %%rsp\n\t"
				 "pushfq\n\t"
				 "orq %2, (%%rsp)\n\t"
				 "popfq\n\t"
				 "syscall\n\t"
				 "lea 128(%%rsp), %%rsp"
				 : "=a"(ret)
				 : "a"((long)SYS_kill), "r"(f), "D"(pid),
				   "S"((long)SIGUSR1)
				 : "rcx", "r11", "memory", "cc");
		if (ret != 0)
			return 2;
		S0(SYS_sched_yield);
	}
	return 7;
}

/*
 * Flags a program can set are not the kernel's: NT makes an IRETQ of the
 * kernel fault, TF traps in it after SYSCALL.
 */
int x86_seg_hostile_flags(void)
{
	/* (IR0 hosted does not survive them.) */
	EXPECT(segments_supported(), 0);
	CHECK(exited(in_child(with_flags, 0), 7));
	CHECK(exited(in_child(with_flags, (long)EFL_NT), 7));
	CHECK(exited(in_child(with_flags, (long)EFL_AC), 7));
	CHECK(exited(in_child(with_flags, (long)EFL_IOPL), 7));
	return CONF_PASS;
}

static int iopl_from_frame(long flags)
{
	unsigned long now;

	g_new_cs = SEL_USER_CS;
	g_new_ss = SEL_USER_DS;
	g_new_flags = (unsigned long)flags;
	if (rt_sigaction(SIGUSR1, (void (*)(int))(void *)on_edit, SA_SIGINFO, 0) != 0)
		return 1;
	S2(SYS_kill, S0(SYS_getpid), SIGUSR1);
	__asm__ volatile("pushfq\n\tpopq %0" : "=r"(now));
	if (now & (EFL_IOPL | EFL_VM))
		return 2;
	__asm__ volatile("cli");
	return 3;
}

/*
 * A signal frame does not give a program the I/O privilege level, which
 * would let it mask interrupts and reach every port.
 */
int x86_sigreturn_no_iopl(void)
{
	CHECK(died_of(in_child(iopl_from_frame,
			       (long)(EFL_NT | EFL_IOPL | EFL_VM)), SIGSEGV));
	return CONF_PASS;
}

int x86_seg_trap_flag(void)
{
	/* SIGTRAP where TF is honoured, as on Linux; IR0 drops the flag. */
	int status = in_child(with_flags, (long)EFL_TF);

	CHECK(exited(status, 7) || died_of(status, SIGTRAP));
	return CONF_PASS;
}

static volatile int g_int3_code;

static void on_int3(int sig, siginfo_t *info, void *context)
{
	(void)sig;
	(void)context;
	g_int3_code = info->si_code;
}

/* The breakpoint instruction: a debugger knows it by its si_code. */
int x86_int3_code(void)
{
	struct ksigaction old;

	EXPECT(rt_sigaction(SIGTRAP, (void (*)(int))(void *)on_int3, SA_SIGINFO,
			    &old), 0);
	g_int3_code = 0;
	__asm__ volatile("int3");
	EXPECT(g_int3_code, SI_KERNEL);
	EXPECT(rt_sigaction(SIGTRAP, old.handler, old.flags, 0), 0);
	return CONF_PASS;
}

/* struct user_regs_struct of <sys/user.h>. */
struct regs64
{
	unsigned long r15, r14, r13, r12, bp, bx, r11, r10, r9, r8, ax, cx, dx;
	unsigned long si, di, orig_ax, ip, cs, flags, sp, ss, fs_base, gs_base;
	unsigned long ds, es, fs, gs;
};

#define PT_TRACEME_ 0
#define PT_CONT_ 7
#define PT_GETREGS_ 12
#define PT_SETREGS_ 13
#define PT_SYSCALL_ 24

static long pt(long request, long pid, long addr, void *data)
{
	return S4(SYS_ptrace, request, pid, addr, data);
}

static int stopped_by(long pid, int sig)
{
	int status;

	return conf_child_status(pid, &status, WAIT_MS) == pid &&
	       (status & 0xff) == 0x7f && (status >> 8) == sig;
}

/* SIGUSR1 to @pid until it finds it in 32-bit code: its registers. */
static int stop_in_code32(long pid, struct regs64 *r)
{
	int i;

	for (i = 0; i < 200; i++)
	{
		if (S2(SYS_kill, pid, SIGUSR1) != 0 || !stopped_by(pid, SIGUSR1) ||
		    pt(PT_GETREGS_, pid, 0, r) != 0)
			return 0;
		if (r->cs == SEL_USER32_CS)
			return 1;
		if (pt(PT_CONT_, pid, 0, 0) != 0)
			return 0;
		rt_sleep_ms(5);
	}
	return 0;
}

static void ptrace_child(void)
{
	struct user_desc d = data_desc(1, 0);

	if (modify_ldt(0x11, &d, sizeof(d)) != 0 ||
	    pt(PT_TRACEME_, 0, 0, 0) != 0)
		rt_exit(100);
	S2(SYS_kill, S0(SYS_getpid), SIGSTOP);
	SEG_SET(gs, LDT_SEL(1));
	SEG_SET(es, SEL_USER_DS);
	/* The tracer takes it out of the loop, to fn32_ud2_after. */
	if (call32(fn32_spin) != SEL_USER32_CS)
		rt_exit(101);
	S2(SYS_kill, S0(SYS_getpid), SIGSTOP);
	/* And here it moved GS to a base of its own. */
	if (SEG_GET(gs) != 0 || SEG_WORD(gs, 4) != 0xb1)
		rt_exit(102);
	S0(SYS_getppid);	/* never returns: sent to fn32_spin */
	rt_exit(103);
}

/* A tracer sees where 32-bit code is and can send the task there. */
int x86_seg_ptrace(void)
{
	struct regs64 r = { 0 };
	struct regs64 set;
	int status;
	long pid;

	EXPECT(segments_supported(), 0);
	segdata_init();
	pid = rt_fork();
	CHECK(pid >= 0);
	if (pid == 0)
		ptrace_child();
	CHECK(stopped_by(pid, SIGSTOP));
	EXPECT(pt(PT_CONT_, pid, 0, 0), 0);
	CHECK(stop_in_code32(pid, &r));
	EXPECT(r.ss, SEL_USER_DS);
	EXPECT(r.gs, LDT_SEL(1));
	EXPECT(r.gs_base, low(g_segdata[0]));
	EXPECT(r.es, SEL_USER_DS);
	EXPECT(r.ds, SEL_USER_DS);
	EXPECT(r.fs, 0);

	/* Selectors of another ring are refused, and change nothing. */
	set = r;
	set.cs = 0x10;
	EXPECT_ERR(pt(PT_SETREGS_, pid, 0, &set), EIO);
	set = r;
	set.ss = 0;
	EXPECT_ERR(pt(PT_SETREGS_, pid, 0, &set), EIO);
	set = r;
	set.gs = 0x18;
	EXPECT_ERR(pt(PT_SETREGS_, pid, 0, &set), EIO);
	EXPECT(pt(PT_GETREGS_, pid, 0, &set), 0);
	CHECK(rt_memeq(&set, &r, sizeof(r)));

	/* Nor does a tracer give the I/O privilege level. */
	r.ip = low(fn32_ud2_after);
	/* Without the word the loop may have pushed. */
	r.sp = (r.sp + 15) & ~15UL;
	r.flags |= EFL_IOPL;
	EXPECT(pt(PT_SETREGS_, pid, 0, &r), 0);
	EXPECT(pt(PT_CONT_, pid, 0, 0), 0);
	CHECK(stopped_by(pid, SIGSTOP));
	EXPECT(pt(PT_GETREGS_, pid, 0, &r), 0);
	EXPECT(r.cs, SEL_USER_CS);
	EXPECT(r.flags & EFL_IOPL, 0);
	r.gs = 0;
	r.gs_base = low(g_segdata[1]);
	EXPECT(pt(PT_SETREGS_, pid, 0, &r), 0);

	/* From a system call, whose way out is another. */
	EXPECT(pt(PT_SYSCALL_, pid, 0, 0), 0);
	CHECK(stopped_by(pid, SIGTRAP));	/* getppid, in */
	EXPECT(pt(PT_SYSCALL_, pid, 0, 0), 0);
	CHECK(stopped_by(pid, SIGTRAP));	/* and out */
	EXPECT(pt(PT_GETREGS_, pid, 0, &r), 0);
	r.ip = low(fn32_spin);
	r.cs = SEL_USER32_CS;
	r.sp = stack_top(1) - 64;
	EXPECT(pt(PT_SETREGS_, pid, 0, &r), 0);
	EXPECT(pt(PT_CONT_, pid, 0, 0), 0);
	rt_sleep_ms(5);
	CHECK(stop_in_code32(pid, &r));
	/* The loop pushes a word and pops it. */
	CHECK(r.sp == stack_top(1) - 64 || r.sp == stack_top(1) - 68);

	/* A CS that selects nothing of ring 3 is the tracee's problem. */
	r.cs = 0x53;
	EXPECT(pt(PT_SETREGS_, pid, 0, &r), 0);
	EXPECT(pt(PT_CONT_, pid, 0, 0), 0);
	EXPECT(conf_child_status(pid, &status, WAIT_MS), pid);
	/* (Linux stops for the tracer; IR0 does not on a fault yet.) */
	CHECK((status & 0xff) == 0x7f ? status >> 8 == SIGSEGV :
					died_of(status, SIGSEGV));
	S2(SYS_kill, pid, SIGKILL);
	return CONF_PASS;
}

/* A core dump has the segment registers and bases of the dead thread. */
int x86_seg_core_dump(void)
{
	/* ELF header, a program header, the first note up to its registers. */
	static struct
	{
		Elf64_Ehdr eh;
		Elf64_Phdr ph;
	} head;
	static struct
	{
		Elf64_Nhdr nh;
		char name[8];
		unsigned char common[112];	/* of struct elf_prstatus */
		struct regs64 regs;
	} __attribute__((packed)) note;
	struct rlimit rl = { RLIM_INFINITY, RLIM_INFINITY };
	struct user_desc d = data_desc(1, 0);
	int status;
	long pid;
	long fd;

	if (!conf_guest)
		return CONF_TCONF;	/* its core(5) may be a pipe */
	segdata_init();
	EXPECT(modify_ldt(0x11, &d, sizeof(d)), 0);
	S1(SYS_unlink, "core");
	pid = rt_fork();
	CHECK(pid >= 0);
	if (pid == 0)
	{
		if (S4(SYS_prlimit64, 0, RLIMIT_CORE, &rl, 0) != 0)
			rt_exit(100);
		SEG_SET(gs, LDT_SEL(1));
		SEG_SET(es, SEL_USER_DS);
		call32(fn32_ud2);
		rt_exit(101);
	}
	EXPECT(conf_child_status(pid, &status, WAIT_MS), pid);
	CHECK(died_of(status, SIGILL));
	OK(fd, S3(SYS_open, "core", O_RDONLY, 0));
	EXPECT(S3(SYS_read, fd, &head, sizeof(head)), sizeof(head));
	EXPECT(head.ph.p_type, PT_NOTE);
	EXPECT(S4(SYS_pread64, fd, &note, sizeof(note), head.ph.p_offset),
	       sizeof(note));
	S1(SYS_close, fd);
	S1(SYS_unlink, "core");
	EXPECT(note.nh.n_type, NT_PRSTATUS);
	EXPECT(note.regs.ip, low(fn32_ud2));
	EXPECT(note.regs.cs, SEL_USER32_CS);
	EXPECT(note.regs.ss, SEL_USER_DS);
	EXPECT(note.regs.es, SEL_USER_DS);
	EXPECT(note.regs.ds, 0);
	EXPECT(note.regs.gs, LDT_SEL(1));
	EXPECT(note.regs.gs_base, low(g_segdata[0]));
	return CONF_PASS;
}

/* Tables that grow, shrink and go while tasks that use them switch. */
int x86_ldt_churn(void)
{
	long pid[8];
	int status;
	int i;
	int bad = 0;

	EXPECT(segments_supported(), 0);
	segdata_init();
	for (i = 0; i < 8; i++)
	{
		pid[i] = rt_fork();
		CHECK(pid[i] >= 0);
		if (pid[i] == 0)
		{
			long end = rt_now_ms() + SPIN_MS;
			unsigned int n = (unsigned int)i;

			while (rt_now_ms() < end)
			{
				struct user_desc d;
				unsigned int nr = 1 + n % 2000;

				d = data_desc(nr, (int)(n & 1));
				if (modify_ldt(0x11, &d, sizeof(d)) != 0)
					rt_exit(1);
				SEG_SET(gs, LDT_SEL(nr));
				S0(SYS_sched_yield);
				if (SEG_WORD(gs, 4) != ((n & 1) ? 0xb1 : 0xa1))
					rt_exit(2);
				if (n % 50 == 0 && rt_fork() == 0)
					rt_exit(0);
				n += 7;
			}
			rt_exit(0);
		}
	}
	for (i = 0; i < 8; i++)
	{
		if (conf_child_status(pid[i], &status, WAIT_MS) != pid[i] ||
		    !exited(status, 0))
			bad++;
	}
	EXPECT(bad, 0);
	return CONF_PASS;
}

#else

int x86_seg_exec_probe(void)
{
	return 0;
}

#define X86_ONLY(name)                                                       \
	int name(void)                                                       \
	{                                                                    \
		return CONF_TCONF;                                           \
	}

X86_ONLY(x86_seg_selectors)
X86_ONLY(x86_seg_preempt)
X86_ONLY(x86_seg_signal)
X86_ONLY(x86_seg_ia32_entries)
X86_ONLY(x86_seg_tls)
X86_ONLY(x86_ldt_calls)
X86_ONLY(x86_ldt_segments)
X86_ONLY(x86_seg_exec)
X86_ONLY(x86_ldt_shared_by_threads)
X86_ONLY(x86_ldt_revoked_under_thread)
X86_ONLY(x86_seg_bad_sigreturn)
X86_ONLY(x86_seg_lenient_ss)
X86_ONLY(x86_seg_hostile_flags)
X86_ONLY(x86_seg_trap_flag)
X86_ONLY(x86_int3_code)
X86_ONLY(x86_sigreturn_no_iopl)
X86_ONLY(x86_seg_ptrace)
X86_ONLY(x86_seg_core_dump)
X86_ONLY(x86_ldt_churn)

#endif
