/* SPDX-License-Identifier: GPL-3.0-only */
/*
 * What a debugger sees of a static i386 program, and an i386 debugger, for
 * cases_x86_ia32.c: argv[1] says which part to run.
 */

#include "ia32.h"

#define EFAULT_		14
#define EIO_		5
#define SIGTRAP_	5
#define GUARD		0x5a5a5a5aU
#define BAD		0xfffffff8U

#define TRACEME_	0
#define PEEKDATA_	2
#define PEEKUSER_	3
#define POKEUSER_	6
#define SINGLESTEP_	9
#define GETFPREGS_	14
#define GETFPXREGS_	18
#define SETFPXREGS_	19
#define NT_PRXFPREG_	0x46e62b7f
#define ENOSPC_		28
#define FPREGS_WORDS	27
#define FPXREGS_WORDS	128
#define USER32_END	284
#define DR32(n)		(252 + 4 * (n))
#define POKEDATA_	5
#define CONT_		7
#define GETREGS_	12
#define SETREGS_	13
#define GETSIGINFO_	0x4202
#define GETREGSET_	0x4204
#define SETREGSET_	0x4205
#define NT_PRSTATUS_	1

/* struct user_regs_struct of i386, in the order of the kernel. */
enum
{
	R_EBX, R_ECX, R_EDX, R_ESI, R_EDI, R_EBP, R_EAX, R_DS, R_ES, R_FS,
	R_GS, R_ORIG_EAX, R_EIP, R_CS, R_EFLAGS, R_ESP, R_SS, R_COUNT,
};

struct iov
{
	void *base;
	uint32_t len;
};

static uint32_t words[2] = { 0x600d600d, GUARD };
static uint32_t auxv_file[64];

__asm__(".text\n"
	".globl _start\n"
	"_start:\n"
	"	mov %esp, %eax\n"
	"	and $-16, %esp\n"
	"	sub $12, %esp\n"
	"	push %eax\n"
	"	call start_c\n"
	"	hlt\n"
	/* INT3 or UD2 with registers that are known; then exit(EBX). */
	".macro known\n"
	"	fninit\n"
	"	fld1\n"
	"	mov $0x11223344, %ebx\n"
	"	mov $0x81020304, %ecx\n"
	"	mov $0x55667788, %edx\n"
	"	mov $0x99aabbcc, %esi\n"
	"	mov $0xddeeff00, %edi\n"
	"	mov $0xf1f2f3f4, %ebp\n"
	"	mov $0x7f7e7d7c, %eax\n"
	".endm\n"
	".globl trap_here\n"
	"trap_here:\n"
	"	known\n"
	"	int3\n"
	"	mov $1, %eax\n"
	"	int $0x80\n"
	".globl crash_here\n"
	"crash_here:\n"
	"	known\n"
	"	ud2\n");

extern void trap_here(void);
extern void crash_here(void);

static long pt(long request, long pid, long addr, void *data)
{
	return SC(__NR_ptrace, request, pid, addr, data, 0, 0);
}

static long wait_status(long pid)
{
	int status = 0;

	CHECK(SC3(__NR_waitpid, pid, &status, 0) == pid);
	return status;
}

static void run_tracer(void)
{
	uint32_t regs[R_COUNT + 1];
	uint32_t info[33];
	uint32_t got[2] = { 0, GUARD };
	struct iov io = { regs, 1000 };
	long pid = SC3(__NR_fork, 0, 0, 0);

	if (pid == 0)
	{
		CHECK(pt(TRACEME_, 0, 0, 0) == 0);
		trap_here();
	}
	CHECK(wait_status(pid) == (SIGTRAP_ << 8 | 0x7f));

	regs[R_COUNT] = info[32] = GUARD;
	CHECK(pt(GETREGS_, pid, 0, regs) == 0);
	CHECK(regs[R_COUNT] == GUARD);
	CHECK(regs[R_EBX] == 0x11223344 && regs[R_ECX] == 0x81020304 &&
	      regs[R_EDX] == 0x55667788 && regs[R_ESI] == 0x99aabbcc);
	CHECK(regs[R_EDI] == 0xddeeff00 && regs[R_EBP] == 0xf1f2f3f4 &&
	      regs[R_EAX] == 0x7f7e7d7c && regs[R_ORIG_EAX] == 0xffffffffU);
	CHECK(regs[R_CS] == 0x23 && regs[R_SS] == 0x2b && regs[R_DS] == 0x2b);
	CHECK(regs[R_EIP] > (uint32_t)trap_here && regs[R_ESP] >= 0xff000000U);

	CHECK(pt(GETSIGINFO_, pid, 0, info) == 0);
	CHECK(info[0] == SIGTRAP_ && info[32] == GUARD);
	CHECK(pt(PEEKUSER_, pid, 4 * R_ESI, got) == 0);
	CHECK(got[0] == 0x99aabbcc && got[1] == GUARD);
	CHECK(pt(PEEKUSER_, pid, 2, got) == -EIO_);
	CHECK(pt(PEEKDATA_, pid, (long)words, got) == 0);
	CHECK(got[0] == 0x600d600d && got[1] == GUARD);
	CHECK(pt(PEEKDATA_, pid, 0x10, got) == -EIO_);
	/* Four bytes and no more. */
	CHECK(pt(POKEDATA_, pid, (long)words, (void *)0x12345678) == 0);
	CHECK(pt(PEEKDATA_, pid, (long)words, got) == 0);
	CHECK(got[0] == 0x12345678);
	CHECK(pt(PEEKDATA_, pid, (long)&words[1], got) == 0);
	CHECK(got[0] == GUARD);

	/* The buffer is on the stack, above 2 GiB. */
	regs[R_EBX] = 0;
	CHECK(pt(GETREGSET_, pid, NT_PRSTATUS_, &io) == 0);
	CHECK(io.len == 4 * R_COUNT && io.base == regs);
	CHECK(regs[R_EBX] == 0x11223344 && regs[R_COUNT] == GUARD);
	io.len = 4;
	regs[R_EBX] = 41;
	CHECK(pt(SETREGSET_, pid, NT_PRSTATUS_, &io) == 0);
	CHECK(pt(GETREGS_, pid, 0, regs) == 0);
	CHECK(regs[R_EBX] == 41 && regs[R_ECX] == 0x81020304);

	CHECK(pt(GETREGS_, pid, 0, (void *)BAD) == -EFAULT_);
	CHECK(pt(SETREGS_, pid, 0, (void *)BAD) == -EFAULT_);
	CHECK(pt(GETREGSET_, pid, NT_PRSTATUS_, (void *)(BAD + 4)) ==
	      -EFAULT_);
	io.base = (void *)BAD;
	io.len = 68;
	CHECK(pt(GETREGSET_, pid, NT_PRSTATUS_, &io) == -EFAULT_);

	regs[R_EBX] = 42;
	CHECK(pt(SETREGS_, pid, 0, regs) == 0);
	CHECK(pt(CONT_, pid, 0, 0) == 0);
	CHECK(wait_status(pid) == 42 << 8);
}

/* The rest of what a 32-bit debugger asks for (struct user32). */
static void run_debugger(void)
{
	uint32_t regs[R_COUNT + 1];
	uint32_t fp[129];
	uint32_t got[2] = { 0, GUARD };
	struct iov io = { fp, 1000 };
	uint32_t eip;
	long ret;
	long pid = SC3(__NR_fork, 0, 0, 0);

	if (pid == 0)
	{
		CHECK(pt(TRACEME_, 0, 0, 0) == 0);
		trap_here();
	}
	CHECK(wait_status(pid) == (SIGTRAP_ << 8 | 0x7f));

	fp[FPREGS_WORDS] = GUARD;
	CHECK(pt(GETFPREGS_, pid, 0, fp) == 0);
	CHECK((fp[0] & 0xffff) == 0x37f && fp[FPREGS_WORDS] == GUARD);
	fp[FPXREGS_WORDS] = GUARD;
	CHECK(pt(GETFPXREGS_, pid, 0, fp) == 0);
	CHECK((fp[0] & 0xffff) == 0x37f && fp[6] == 0x1f80 &&
	      fp[FPXREGS_WORDS] == GUARD);
	/* xmm3, and back in the regset of the same registers. */
	fp[40 + 3 * 4] = 0xabcdef01;
	CHECK(pt(SETFPXREGS_, pid, 0, fp) == 0);
	fp[40 + 3 * 4] = 0;
	io.len = 512;
	CHECK(pt(GETREGSET_, pid, NT_PRXFPREG_, &io) == 0);
	CHECK(io.len == 512 && fp[40 + 3 * 4] == 0xabcdef01);

	CHECK(pt(GETREGS_, pid, 0, regs) == 0);
	eip = regs[R_EIP];
	CHECK(pt(POKEUSER_, pid, 4 * R_EBX, (void *)43) == 0);
	CHECK(pt(PEEKUSER_, pid, 4 * R_EBX, got) == 0);
	CHECK(got[0] == 43 && got[1] == GUARD);
	CHECK(pt(POKEUSER_, pid, 4 * R_CS, (void *)8) == -EIO_);
	CHECK(pt(PEEKUSER_, pid, USER32_END, got) == -EIO_);
	CHECK(pt(POKEUSER_, pid, 120, 0) == 0);
	CHECK(pt(POKEUSER_, pid, DR32(4), 0) == -EIO_);
	ret = pt(POKEUSER_, pid, DR32(3), &words[0]);
	if (ret != -ENOSPC_)
	{
		CHECK(ret == 0);
		CHECK(pt(PEEKUSER_, pid, DR32(3), got) == 0);
		CHECK(got[0] == (uint32_t)&words[0] && got[1] == GUARD);
	}

	/* One MOV of five bytes. */
	CHECK(pt(SINGLESTEP_, pid, 0, 0) == 0);
	CHECK(wait_status(pid) == (SIGTRAP_ << 8 | 0x7f));
	CHECK(pt(GETREGS_, pid, 0, regs) == 0);
	CHECK(regs[R_EIP] == eip + 5 && regs[R_EAX] == 1);
	CHECK(pt(CONT_, pid, 0, 0) == 0);
	CHECK(wait_status(pid) == 43 << 8);
}

/* /proc/self/auxv is what the kernel put on the stack, in words of 32 bits. */
static void run_auxv(uint32_t *sp)
{
	uint32_t *at = sp + 1 + sp[0] + 1;
	uint32_t n;
	long fd = SC3(__NR_open, "/proc/self/auxv", 0, 0);
	long len;

	while (*at)
		at++;
	at++;
	for (n = 0; at[n]; n += 2)
		;
	n += 2;
	CHECK(fd >= 0);
	len = SC3(__NR_read, fd, auxv_file, sizeof(auxv_file));
	CHECK(len >= (long)(4 * n));
	while (n--)
		CHECK(auxv_file[n] == at[n]);
}

static __attribute__((used, noreturn)) void start_c(uint32_t *sp)
{
	const char *what = sp[0] > 1 ? (const char *)sp[2] : "";

	if (same(what, "tracer"))
		run_tracer();
	else if (same(what, "debugger"))
		run_debugger();
	else if (same(what, "auxv"))
		run_auxv(sp);
	else if (same(what, "trap"))
	{
		CHECK(pt(TRACEME_, 0, 0, 0) == 0);
		trap_here();
	}
	else if (same(what, "crash"))
		crash_here();
	else
		fail(__FILE__, __LINE__);
	SC3(__NR_write, 1, "# ia32dbg ok\n", length("# ia32dbg ok\n"));
	quit(0);
}
