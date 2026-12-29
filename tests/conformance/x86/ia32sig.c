/* SPDX-License-Identifier: GPL-3.0-only */
/*
 * Signals of a static i386 program, for cases_x86_ia32.c: argv[1] says which
 * part to run. The structures are those of the Linux headers for i386.
 */

#include <asm/sigcontext.h>
#include <asm/siginfo.h>
#include "ia32.h"

#define USER32_CS	0x23
#define USER_CS		0x33
#define USER_DS		0x2b
#define KERNEL_CS	0x08
#define KERNEL_DS	0x10

#define EPERM_		1
#define ENOMEM_		12
#define EFAULT_		14
#define EINVAL_		22

#define SIGKILL_	9
#define SIGUSR1_	10
#define SIGSEGV_	11
#define SIGUSR2_	12
#define SIGCHLD_	17
#define SIGSTOP_	19
#define SIGRT_		40

#define SA_SIGINFO_	0x00000004U
#define SA_IA32_ABI_	0x02000000U
#define SA_RESTORER_	0x04000000U
#define SA_ONSTACK_	0x08000000U

#define SS_ONSTACK_	1
#define SS_DISABLE_	2
#define ALTSTACK_BYTES	8192

#define EFLAGS_FIXED_IF	0x202
#define EFLAGS_CF	0x1
#define EFLAGS_TF	0x100
#define EFLAGS_DF	0x400
/* IOPL, VM, VIF and VIP: ring 3 has no say. NT it can set by POPF. */
#define EFLAGS_SYSTEM	0x1a3000

#define DIED_OF(status, sig) (((status) & 0x7f) == (sig))

/* The registers of a system call, in the order that call_regs() has. */
enum { R_BX, R_CX, R_DX, R_SI, R_DI, R_BP, R_COUNT };

struct action
{
	void *handler;
	uint32_t flags;
	void *restorer;
	uint32_t mask[2];
};

struct altstack
{
	void *sp;
	int flags;
	uint32_t size;
};

struct ucontext
{
	uint32_t flags;
	uint32_t link;
	struct altstack stack;
	struct sigcontext_32 mc;
	uint32_t mask[2];
};

struct frame
{
	uint32_t pretcode;
	int sig;
	struct sigcontext_32 sc;
	struct _fpstate_32 unused;
	uint32_t extramask;
	uint8_t retcode[8];
};

struct rt_frame
{
	uint32_t pretcode;
	int sig;
	siginfo_t *pinfo;
	struct ucontext *puc;
	siginfo_t info;
	struct ucontext uc;
	uint8_t retcode[8];
};

_Static_assert(sizeof(struct frame) == 732, "struct sigframe_ia32");
_Static_assert(sizeof(struct rt_frame) == 268, "struct rt_sigframe_ia32");

void restore(void);
void restore_rt(void);
void handler_entry(void);
void exit_ok(void);
void exit_ok64(void);

/* What a handler starts with, before any code of the compiler ran. */
uint32_t entry_regs[4];		/* eax ecx edx esp */
uint16_t entry_segs[4];		/* cs ss ds es */
uint32_t entry_flags;
void (*volatile handle)(void *frame);

/* call_regs(): the system call, and what came back. */
uint32_t in_nr;
uint32_t in_regs[R_COUNT];
uint32_t in_sp;
uint32_t in_ip;
uint32_t out_ax;
uint32_t out_regs[R_COUNT];
uint32_t out_sp;
uint32_t out_flags;
uint16_t out_segs[4];		/* ds es fs gs */
uint8_t xmm_in[16] __attribute__((aligned(16)));
uint8_t xmm_out[16] __attribute__((aligned(16)));
double st_out;

__asm__(".text\n"
	".globl _start\n"
	"_start:\n"
	"	mov %esp, %eax\n"
	"	and $-16, %esp\n"
	"	sub $12, %esp\n"
	"	push %eax\n"
	"	call start_c\n"
	"	hlt\n"
	"restore:\n"
	"	pop %eax\n"
	"	mov $119, %eax\n"
	"	int $0x80\n"
	"	hlt\n"
	"restore_rt:\n"
	"	mov $173, %eax\n"
	"	int $0x80\n"
	"	hlt\n"
	"handler_entry:\n"
	"	mov %eax, entry_regs\n"
	"	mov %ecx, entry_regs+4\n"
	"	mov %edx, entry_regs+8\n"
	"	mov %esp, entry_regs+12\n"
	"	mov %cs, entry_segs\n"
	"	mov %ss, entry_segs+2\n"
	"	mov %ds, entry_segs+4\n"
	"	mov %es, entry_segs+6\n"
	"	pushf\n"
	"	popl entry_flags\n"
	"	mov %esp, %eax\n"
	"	sub $8, %esp\n"
	"	push %eax\n"
	/* The FP state is the handler's, and what it does to it is lost. */
	"	fninit\n"
	"	xorps %xmm0, %xmm0\n"
	"	call *handle\n"
	"	add $12, %esp\n"
	"	ret\n"
	/* No stack from here on: there may be none. */
	"exit_ok:\n"
	"	mov $252, %eax\n"
	"	xor %ebx, %ebx\n"
	"	int $0x80\n"
	"	hlt\n"
	".code64\n"
	"exit_ok64:\n"
	"	mov $231, %eax\n"
	"	xor %edi, %edi\n"
	"	syscall\n"
	"	hlt\n"
	".code32\n"
	"call_regs:\n"
	"	push %ebx\n"
	"	push %esi\n"
	"	push %edi\n"
	"	push %ebp\n"
	"	movaps xmm_in, %xmm0\n"
	"	fninit\n"
	"	fldpi\n"
	"	mov %esp, in_sp\n"
	"	movl $1f, in_ip\n"
	"	mov in_nr, %eax\n"
	"	mov in_regs, %ebx\n"
	"	mov in_regs+4, %ecx\n"
	"	mov in_regs+8, %edx\n"
	"	mov in_regs+12, %esi\n"
	"	mov in_regs+16, %edi\n"
	"	mov in_regs+20, %ebp\n"
	"	std\n"
	"	stc\n"
	"	int $0x80\n"
	"1:	mov %eax, out_ax\n"
	"	pushf\n"
	"	popl out_flags\n"
	/* Neither DF nor AC for the code after. */
	"	pushl $0x202\n"
	"	popf\n"
	"	mov %ebx, out_regs\n"
	"	mov %ecx, out_regs+4\n"
	"	mov %edx, out_regs+8\n"
	"	mov %esi, out_regs+12\n"
	"	mov %edi, out_regs+16\n"
	"	mov %ebp, out_regs+20\n"
	"	mov %esp, out_sp\n"
	"	mov %ds, out_segs\n"
	"	mov %es, out_segs+2\n"
	"	mov %fs, out_segs+4\n"
	"	mov %gs, out_segs+6\n"
	"	mov %ds, %eax\n"
	"	mov %eax, %es\n"
	"	movaps %xmm0, xmm_out\n"
	"	fstpl st_out\n"
	"	pop %ebp\n"
	"	pop %edi\n"
	"	pop %esi\n"
	"	pop %ebx\n"
	"	ret\n");

static volatile int handled;
static uint8_t altstack_mem[ALTSTACK_BYTES] __attribute__((aligned(16)));

/* A signal to itself, by a call whose registers are all known. */
static void raise_regs(int sig)
{
	int i;

	for (i = 0; i < 16; i++)
		xmm_in[i] = (uint8_t)(0xa0 + i);
	in_nr = __NR_kill;
	in_regs[R_BX] = (uint32_t)SC3(__NR_getpid, 0, 0, 0);
	in_regs[R_CX] = (uint32_t)sig;
	in_regs[R_DX] = 0xd2d2d2d2U;
	in_regs[R_SI] = 0x51515151U;
	in_regs[R_DI] = 0xd1d1d1d1U;
	in_regs[R_BP] = 0xb9b9b9b9U;
	__asm__ volatile("call call_regs"
			 : : : "eax", "ecx", "edx", "memory", "cc", "st",
			   "st(1)", "st(2)", "st(3)", "st(4)", "st(5)",
			   "st(6)", "st(7)");
}

static long action(int sig, void (*fn)(void *), uint32_t flags)
{
	struct action act = { (void *)handler_entry, flags | SA_RESTORER_,
			      flags & SA_SIGINFO_ ? (void *)restore_rt
						  : (void *)restore, { 0, 0 } };

	handle = fn;
	return SC(__NR_rt_sigaction, sig, &act, 0, 8, 0, 0);
}

/* What the registers of raise_regs() are in a frame of it. */
static void check_sigcontext(const struct sigcontext_32 *sc)
{
	const struct _fpstate_32 *fp = (const void *)sc->fpstate;
	int i;

	CHECK(sc->bx == in_regs[R_BX] && sc->cx == in_regs[R_CX]);
	CHECK(sc->dx == in_regs[R_DX] && sc->si == in_regs[R_SI]);
	CHECK(sc->di == in_regs[R_DI] && sc->bp == in_regs[R_BP]);
	CHECK(sc->ax == 0 && sc->ip == in_ip);
	CHECK(sc->sp == in_sp && sc->sp_at_signal == in_sp);
	CHECK(sc->cs == USER32_CS && sc->ss == USER_DS);
	CHECK(sc->ds == USER_DS && sc->es == USER_DS);
	CHECK(sc->fs == 0 && sc->gs == 0);
	CHECK((sc->flags & (EFLAGS_FIXED_IF | EFLAGS_CF | EFLAGS_DF)) ==
	      (EFLAGS_FIXED_IF | EFLAGS_CF | EFLAGS_DF));
	/* The FSAVE image, 0 for "an FXSAVE one follows", and that one. */
	CHECK(fp && fp->magic == 0 && ((uint32_t)fp + 112) % 64 == 0);
	CHECK((fp->cw & 0xffff) == 0x37f && fp->mxcsr == 0x1f80);
	/* One register in use, the last: pi. */
	CHECK((fp->tag & 0xffff) == 0x3fff);
	CHECK(fp->_st[0].exponent == 0x4000 &&
	      fp->_st[0].significand[3] == 0xc90f);
	CHECK(fp->_fxsr_st[0].exponent == 0x4000);
	for (i = 0; i < 16; i++)
		CHECK(((const uint8_t *)&fp->_xmm[0])[i] == xmm_in[i]);
}

static void check_entry(const void *frame, int sig)
{
	CHECK(entry_regs[0] == (uint32_t)sig);
	CHECK(entry_regs[3] == (uint32_t)frame);
	CHECK(((uint32_t)frame + 4) % 16 == 0);
	CHECK(entry_segs[0] == USER32_CS && entry_segs[1] == USER_DS);
	CHECK(entry_segs[2] == USER_DS && entry_segs[3] == USER_DS);
	CHECK((entry_flags & EFLAGS_DF) == 0);
}

static void check_returned(void)
{
	int i;

	for (i = 0; i < R_COUNT; i++)
		CHECK(out_regs[i] == in_regs[i]);
	CHECK(out_ax == 0 && out_sp == in_sp);
	CHECK((out_flags & (EFLAGS_CF | EFLAGS_DF)) == (EFLAGS_CF | EFLAGS_DF));
	CHECK(out_segs[0] == USER_DS && out_segs[1] == USER_DS);
	for (i = 0; i < 16; i++)
		CHECK(xmm_out[i] == xmm_in[i]);
	CHECK(st_out > 3.14159 && st_out < 3.14160);
}

static void on_plain(void *at)
{
	struct frame *f = at;
	uint32_t now[2] = { 0, 0 };

	check_entry(f, SIGUSR1_);
	CHECK(entry_regs[1] == 0 && entry_regs[2] == 0);
	CHECK(f->pretcode == (uint32_t)restore && f->sig == SIGUSR1_);
	check_sigcontext(&f->sc);
	/* The mask it interrupted, in two places. */
	CHECK(f->sc.oldmask == 1U << (SIGUSR2_ - 1));
	CHECK(f->extramask == 1U << (SIGRT_ - 33));
	CHECK(SC(__NR_rt_sigprocmask, 0, 0, now, 8, 0, 0) == 0);
	CHECK(now[0] == (1U << (SIGUSR2_ - 1) | 1U << (SIGUSR1_ - 1)));
	CHECK(f->retcode[0] == 0x58 && f->retcode[1] == 0xb8 &&
	      f->retcode[2] == __NR_sigreturn && f->retcode[6] == 0xcd);
	handled++;
}

static void on_siginfo(void *at)
{
	struct rt_frame *f = at;

	check_entry(f, SIGUSR1_);
	CHECK(f->pretcode == (uint32_t)restore_rt && f->sig == SIGUSR1_);
	CHECK(f->pinfo == &f->info && f->puc == &f->uc);
	CHECK(entry_regs[2] == (uint32_t)f->pinfo);
	CHECK(entry_regs[1] == (uint32_t)f->puc);
	CHECK(f->info.si_signo == SIGUSR1_ && f->info.si_code == SI_USER);
	CHECK(f->info.si_pid == SC3(__NR_getpid, 0, 0, 0));
	CHECK(f->info.si_uid == (uint32_t)SC3(__NR_getuid32, 0, 0, 0));
	CHECK(f->uc.link == 0 && f->uc.stack.sp == 0 &&
	      f->uc.stack.size == 0);
	CHECK(f->uc.mask[0] == 1U << (SIGUSR2_ - 1));
	CHECK(f->uc.mask[1] == 1U << (SIGRT_ - 33));
	check_sigcontext(&f->uc.mc);
	CHECK(f->retcode[0] == 0xb8 && f->retcode[1] == __NR_rt_sigreturn);
	handled++;
}

/* Both frames, as they are at the handler and as they come back. */
static void run_frames(void)
{
	uint32_t mask[2] = { 1U << (SIGUSR2_ - 1), 1U << (SIGRT_ - 33) };
	uint32_t now[2] = { 0, 0 };

	CHECK(SC(__NR_rt_sigprocmask, 2, mask, 0, 8, 0, 0) == 0);
	CHECK(action(SIGUSR1_, on_plain, 0) == 0);
	raise_regs(SIGUSR1_);
	CHECK(handled == 1);
	check_returned();
	CHECK(action(SIGUSR1_, on_siginfo, SA_SIGINFO_) == 0);
	raise_regs(SIGUSR1_);
	CHECK(handled == 2);
	check_returned();
	CHECK(SC(__NR_rt_sigprocmask, 0, 0, now, 8, 0, 0) == 0);
	CHECK(now[0] == mask[0] && now[1] == mask[1]);
}

static void run_action(void)
{
	struct action act = { (void *)handler_entry,
			      SA_RESTORER_ | SA_IA32_ABI_ | 0x400,
			      (void *)restore, { 0x55U, 0xaaU } };
	struct action old;

	((uint8_t *)&old)[19] = 0x77;
	CHECK(SC(__NR_rt_sigaction, SIGUSR1_, &act, &old, 8, 0, 0) == 0);
	CHECK(old.handler == 0 && old.flags == 0 && old.mask[1] == 0);
	CHECK(SC(__NR_rt_sigaction, SIGUSR1_, 0, &old, 8, 0, 0) == 0);
	CHECK(old.handler == act.handler && old.restorer == act.restorer);
	/* What it is no flag of, and what the kernel keeps for itself. */
	CHECK(old.flags == SA_RESTORER_);
	CHECK(old.mask[0] == 0x55 && old.mask[1] == 0xaa);
	CHECK(SC(__NR_rt_sigaction, SIGUSR1_, 0, 0, 4, 0, 0) == -EINVAL_);
	CHECK(SC(__NR_rt_sigaction, SIGUSR1_, 0, 0, 128, 0, 0) == -EINVAL_);
	CHECK(SC(__NR_rt_sigaction, SIGKILL_, &act, 0, 8, 0, 0) == -EINVAL_);
	CHECK(SC(__NR_rt_sigaction, SIGUSR1_, 0xfffffff0U, 0, 8, 0, 0) ==
	      -EFAULT_);
	CHECK(SC(__NR_rt_sigaction, SIGUSR1_, 0, 0xfffffff0U, 8, 0, 0) ==
	      -EFAULT_);
}

/* A handler changes the program through its frame. */
static void on_edit(void *at)
{
	struct rt_frame *f = at;
	struct _fpstate_32 *fp = (void *)f->uc.mc.fpstate;

	f->uc.mc.si = 0x12345678;
	f->uc.mc.ax = (uint32_t)-512;	/* ERESTARTSYS: no call starts again */
	f->uc.mc.flags &= ~EFLAGS_CF;
	/* The FSAVE image counts for the x87: 2.0. */
	fp->_st[0].exponent = 0x4000;
	fp->_st[0].significand[3] = 0x8000;
	fp->_st[0].significand[2] = 0;
	fp->_st[0].significand[1] = 0;
	fp->_st[0].significand[0] = 0;
	((uint8_t *)&fp->_xmm[0])[0] = 0x11;
	f->uc.mask[0] = 0xffffffffU;
	handled++;
}

static void run_edit(void)
{
	uint32_t now[2] = { 0, 0 };

	CHECK(action(SIGUSR1_, on_edit, SA_SIGINFO_) == 0);
	/* A register that this program has not used until here. */
	CHECK(SC3(__NR_kill, SC3(__NR_getpid, 0, 0, 0), SIGUSR1_, 0) == -512);
	__asm__ volatile("movaps %%xmm0, xmm_out" : : : "memory");
	CHECK(xmm_out[0] == 0x11 && xmm_out[1] == 0);
	SC(__NR_rt_sigprocmask, 2, now, 0, 8, 0, 0);
	raise_regs(SIGUSR1_);
	CHECK(handled == 2);
	CHECK(out_regs[R_SI] == 0x12345678 && out_regs[R_DI] == in_regs[R_DI]);
	CHECK(out_ax == (uint32_t)-512);
	CHECK((out_flags & EFLAGS_CF) == 0);
	CHECK(st_out == 2.0);
	CHECK(xmm_out[0] == 0x11 && xmm_out[1] == xmm_in[1]);
	CHECK(SC(__NR_rt_sigprocmask, 0, 0, now, 8, 0, 0) == 0);
	CHECK(now[0] == ~(1U << (SIGKILL_ - 1) | 1U << (SIGSTOP_ - 1)));
}

uint32_t fault_ip;
static int info_code;

static void on_fault(void *at)
{
	struct rt_frame *f = at;

	CHECK(f->info.si_signo == SIGSEGV_ && f->info.si_code == SEGV_MAPERR);
	CHECK((uint32_t)f->info.si_addr == 0x1234);
	CHECK(f->uc.mc.ip == fault_ip && f->uc.mc.cs == USER32_CS);
	f->uc.mc.ip += 2;		/* mov (%ecx), %eax */
	handled++;
}

static void on_queued(void *at)
{
	struct rt_frame *f = at;

	CHECK(f->info.si_code == info_code);
	CHECK(f->info.si_pid == 77 && f->info.si_uid == 88);
	CHECK(f->info.si_int == 0x7654321);
	handled++;
}

static void on_child(void *at)
{
	struct rt_frame *f = at;

	CHECK(f->info.si_signo == SIGCHLD_ && f->info.si_code == CLD_EXITED);
	CHECK(f->info.si_pid > 0 && f->info.si_status == 5);
	CHECK(f->info.si_uid == (uint32_t)SC3(__NR_getuid32, 0, 0, 0));
	handled++;
}

/* siginfo_t by its kinds: a fault, a queued one and a child's. */
static void run_siginfo(void)
{
	siginfo_t info;
	long pid;
	uint32_t i;

	CHECK(action(SIGSEGV_, on_fault, SA_SIGINFO_) == 0);
	__asm__ volatile("movl $1f, fault_ip\n"
			 "1: movl (%%ecx), %%eax"
			 : : "c"(0x1234) : "eax", "memory");
	CHECK(handled == 1);

	for (i = 0; i < sizeof(info); i++)
		((uint8_t *)&info)[i] = 0;
	info.si_code = info_code = SI_QUEUE;
	info.si_pid = 77;
	info.si_uid = 88;
	info.si_int = 0x7654321;
	CHECK(action(SIGRT_, on_queued, SA_SIGINFO_) == 0);
	pid = SC3(__NR_getpid, 0, 0, 0);
	CHECK(SC3(__NR_rt_sigqueueinfo, pid, SIGRT_, &info) == 0);
	CHECK(handled == 2);
	CHECK(SC(__NR_rt_tgsigqueueinfo, pid, pid, SIGRT_, &info, 0, 0) == 0);
	CHECK(handled == 3);
	CHECK(SC3(__NR_rt_sigqueueinfo, pid, SIGRT_, 0xffffff90U) == -EFAULT_);

	CHECK(action(SIGCHLD_, on_child, SA_SIGINFO_) == 0);
	pid = SC3(__NR_fork, 0, 0, 0);
	if (pid == 0)
		quit(5);
	SC3(__NR_waitpid, pid, 0, 0);
	CHECK(handled == 4);
}

static void on_altstack(void *at)
{
	struct rt_frame *f = at;
	struct altstack ss = { 0, SS_DISABLE_, 0 };
	struct altstack old;

	CHECK((uint8_t *)at >= altstack_mem &&
	      f->uc.mc.fpstate < (uint32_t)altstack_mem + ALTSTACK_BYTES);
	CHECK(f->uc.stack.sp == altstack_mem && f->uc.stack.flags == 0 &&
	      f->uc.stack.size == ALTSTACK_BYTES);
	CHECK(SC3(__NR_sigaltstack, 0, &old, 0) == 0);
	CHECK(old.sp == altstack_mem && old.flags == SS_ONSTACK_ &&
	      old.size == ALTSTACK_BYTES);
	CHECK(SC3(__NR_sigaltstack, &ss, 0, 0) == -EPERM_);
	/* rt_sigreturn puts back the one of the frame. */
	f->uc.stack.size = ALTSTACK_BYTES / 2;
	handled++;
}

static void run_altstack(void)
{
	struct altstack ss = { altstack_mem, 0, ALTSTACK_BYTES };
	struct altstack old;

	CHECK(SC3(__NR_sigaltstack, &ss, &old, 0) == 0);
	CHECK(old.flags == SS_DISABLE_ && old.sp == 0 && old.size == 0);
	CHECK(action(SIGUSR1_, on_altstack, SA_SIGINFO_ | SA_ONSTACK_) == 0);
	raise_regs(SIGUSR1_);
	CHECK(handled == 1);
	check_returned();
	CHECK(SC3(__NR_sigaltstack, 0, &old, 0) == 0);
	CHECK(old.flags == 0 && old.size == ALTSTACK_BYTES / 2);
	ss.size = 2047;
	CHECK(SC3(__NR_sigaltstack, &ss, 0, 0) == -ENOMEM_);
	ss.size = 4096;
	ss.flags = 0x40;
	CHECK(SC3(__NR_sigaltstack, &ss, 0, 0) == -EINVAL_);
	CHECK(SC3(__NR_sigaltstack, 0xfffffff8U, 0, 0) == -EFAULT_);
}

/*
 * Frames nobody but this program wrote. Each case runs in a child, which
 * goes on with what the kernel took of it, or dies of SIGSEGV.
 */
enum hostile
{
	CS_NULL,
	CS_KERNEL,
	CS_LDT,
	CS_64,
	SS_KERNEL,
	SS_NULL,
	SELECTORS,
	FLAGS,
	IP_TOP,
	IP_NULL,
	SP_TOP,
	SP_NULL,
	FP_NONE,
	FP_TOP,
	FP_UNMAPPED,
	FP_WRAP,
	FP_MXCSR,
	FP_HEADER,
	FP_PLAIN,
	FP_SIZE,
	SIGRETURN_NO_STACK,
	SIGRETURN_TOP,
	RT_SIGRETURN_NO_STACK,
	STACK_NULL,
	NO_RESTORER,
	HOSTILE_COUNT
};

static int hostile;
static uint32_t xstate_none[16];

static void on_hostile(void *at)
{
	struct sigcontext_32 *sc = &((struct frame *)at)->sc;
	struct _fpstate_32 *fp = (void *)sc->fpstate;
	uint32_t *xstate = (uint32_t *)((uint8_t *)fp + 112 + 512);
	int i;

	/* Without XSAVE there is no such area: the program's stack follows. */
	if (fp->sw_reserved.magic1 != FP_XSTATE_MAGIC1)
		xstate = xstate_none;
	switch (hostile)
	{
	case CS_NULL:
		sc->cs = 0;
		break;
	case CS_KERNEL:
		sc->cs = KERNEL_CS;
		break;
	case CS_LDT:
		sc->cs = 0xfffc;
		break;
	case CS_64:
		sc->cs = USER_CS;
		sc->ip = (uint32_t)exit_ok64;
		break;
	case SS_KERNEL:
		sc->ss = KERNEL_DS;
		break;
	case SS_NULL:
		sc->ss = 0;
		break;
	case SELECTORS:
		sc->es = KERNEL_DS;
		sc->fs = 0xfffc;
		sc->gs = 0xfff8;
		break;
	case FLAGS:
		sc->flags = ~(uint32_t)EFLAGS_TF;
		break;
	case IP_TOP:
		sc->ip = 0xfffffff0U;
		break;
	case IP_NULL:
		sc->ip = 0;
		break;
	case SP_TOP:
		sc->sp = 0xffffffffU;
		sc->ip = (uint32_t)exit_ok;
		break;
	case SP_NULL:
		sc->sp = 0;
		sc->ip = (uint32_t)exit_ok;
		break;
	case FP_NONE:
		sc->fpstate = 0;
		break;
	case FP_TOP:
		sc->fpstate = 0xffffffc0U;
		break;
	case FP_UNMAPPED:
		sc->fpstate = 0x1000;
		break;
	case FP_WRAP:
		sc->fpstate = 0xffffff80U;
		break;
	case FP_MXCSR:
		fp->mxcsr = 0xffffffffU;
		break;
	case FP_HEADER:
		for (i = 0; i < 16; i++)
			xstate[i] = 0xffffffffU;
		break;
	case FP_PLAIN:
		/* An old frame: no XSAVE image, but what FXSAVE has. */
		for (i = 0; i < 12; i++)
			fp->padding2[i] = 0;
		for (i = 0; i < 16; i++)
			xstate[i] = 0xffffffffU;
		break;
	case FP_SIZE:
		fp->sw_reserved.xstate_size = 0xffffff00U;
		fp->sw_reserved.extended_size = 0xffffffffU;
		break;
	}
}

static __attribute__((noreturn)) void sigreturn_at(uint32_t nr, uint32_t sp)
{
	__asm__ volatile("mov %1, %%esp\n"
			 "int $0x80\n"
			 "mov $1, %%ebx\n"
			 "mov $252, %%eax\n"
			 "int $0x80\n"
			 "hlt"
			 : : "a"(nr), "r"(sp));
	__builtin_unreachable();
}

static __attribute__((noreturn)) void hostile_child(void)
{
	struct action act = { (void *)handler_entry, 0, 0, { 0, 0 } };

	CHECK(action(SIGUSR1_, on_hostile, 0) == 0);
	switch (hostile)
	{
	case SIGRETURN_NO_STACK:
		sigreturn_at(__NR_sigreturn, 0);
	case SIGRETURN_TOP:
		sigreturn_at(__NR_sigreturn, 0xfffffff0U);
	case RT_SIGRETURN_NO_STACK:
		sigreturn_at(__NR_rt_sigreturn, 0);
	case STACK_NULL:
		/* No place for the frame of the signal. */
		__asm__ volatile("mov $8, %%esp\n"
				 "int $0x80\n"
				 "mov $1, %%ebx\n"
				 "mov $252, %%eax\n"
				 "int $0x80"
				 : : "a"(__NR_kill),
				   "b"(SC3(__NR_getpid, 0, 0, 0)),
				   "c"(SIGUSR1_));
		__builtin_unreachable();
	case NO_RESTORER:
		CHECK(SC(__NR_rt_sigaction, SIGUSR1_, &act, 0, 8, 0, 0) == 0);
		break;
	}
	raise_regs(SIGUSR1_);
	/* IOPL and the rest stay as they were. */
	CHECK((out_flags & EFLAGS_SYSTEM) == 0 && (out_flags & 0x200) != 0);
	if (hostile == SELECTORS)
		CHECK(out_segs[1] == 0 && out_segs[2] == 0 && out_segs[3] == 0);
	if (hostile == FP_PLAIN)
		CHECK(xmm_out[3] == xmm_in[3] && st_out > 3.14);
	if (hostile == FP_NONE)
		CHECK(xmm_out[3] == 0);
	quit(0);
}

static void run_hostile(void)
{
	for (hostile = 0; hostile < HOSTILE_COUNT; hostile++)
	{
		int status = -1;
		long pid = SC3(__NR_fork, 0, 0, 0);
		int dies = DIED_OF(status, SIGSEGV_);

		if (pid == 0)
			hostile_child();
		CHECK(SC3(__NR_waitpid, pid, &status, 0) == pid);
		dies = DIED_OF(status, SIGSEGV_);
		switch (hostile)
		{
		case CS_64:
		case SELECTORS:
		case FLAGS:
		case SP_TOP:
		case SP_NULL:
		case FP_NONE:
		case FP_PLAIN:
		case FP_SIZE:
			dies = !dies && status == 0;
			break;
		/* Linux with a 32-bit vDSO returns, and so without one not. */
		case NO_RESTORER:
		/* What there is no such state of: taken out, or a fault. */
		case FP_MXCSR:
		case FP_HEADER:
			dies = dies || status == 0;
			break;
		}
		if (!dies)
		{
			char which[] = "# hostile frame 00, status 00000\n";
			int i;

			which[16] = (char)('0' + hostile / 10);
			which[17] = (char)('0' + hostile % 10);
			for (i = 31; i > 26; i--, status /= 10)
				which[i] = (char)('0' + status % 10);
			SC3(__NR_write, 1, which, sizeof(which) - 1);
			CHECK(dies);
		}
	}
}

static __attribute__((used, noreturn)) void start_c(uint32_t *sp)
{
	const char *what = sp[0] > 1 ? (const char *)sp[2] : "";

	if (same(what, "action"))
		run_action();
	else if (same(what, "frames"))
		run_frames();
	else if (same(what, "edit"))
		run_edit();
	else if (same(what, "siginfo"))
		run_siginfo();
	else if (same(what, "altstack"))
		run_altstack();
	else if (same(what, "hostile"))
		run_hostile();
	else
		fail(__FILE__, __LINE__);
	SC3(__NR_write, 1, "# ia32sig ok\n", length("# ia32sig ok\n"));
	quit(0);
}
