/* SPDX-License-Identifier: GPL-3.0-only */
/*
 * Programs with a start code of their own (x86/), and the 32-bit ABI: i386
 * programs, int $0x80 from 64-bit code, and what a hostile one tries.
 * x86-64 only: the other ISAs report TCONF.
 */

#include "conf.h"

#ifdef __x86_64__

#include <elf.h>
#include <linux/filter.h>
#include <linux/seccomp.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/prctl.h>
#include <sys/resource.h>
#include <sys/uio.h>
#include <ucontext.h>

#define WAIT_MS 10000L

/* Numbers of i386. */
#define NR32_FORK		2
#define NR32_READ		3
#define NR32_WRITE		4
#define NR32_GETPPID		64
#define NR32_WRITEV		146
#define NR32_MMAP2		192
#define NR32_STAT64		195
#define NR32_EXIT_GROUP		252

#define AUDIT_I386		0x40000003U
#define AUDIT_X86_64		0xc000003eU

#define PT_SYSCALL_		24
#define PT_GETREGS_		12
#define PT_SETREGS_		13
#define PT_CONT_		7
#define PT_GETREGSET_		0x4204
#define PT_SETREGSET_		0x4205
#define PT_SETOPTIONS_		0x4200
#define PT_GET_SYSCALL_INFO_	0x420e
#define PT_O_SYSGOOD		1
#define PT_ENTRY		1
#define PT_EXIT			2
/* struct user_regs_struct, in words. */
#define PTREG_COUNT		27
#define PTREG_RBX		5
#define PTREG_RSI		13
#define PTREG_ORIG_RAX		15
#define PTREG_CS		17
#define PTREG_EFLAGS		18

/* What no 32-bit call may let through. */
#define HIGH_JUNK		0xdeadbeef00000000UL

/* A program of x86/, linked in as bytes: conf_<name> up to conf_<name>_end. */
#define EMBED(name)                                                          \
	__asm__(".pushsection .rodata\n"                                     \
		".globl conf_" #name ", conf_" #name "_end\n"                \
		"conf_" #name ":\n"                                          \
		"	.incbin \"" X86_PROG_DIR #name "\"\n"                         \
		"conf_" #name "_end:\n"                                      \
		".popsection\n");                                            \
	extern const unsigned char conf_##name[], conf_##name##_end[]

EMBED(regs64);
EMBED(ia32);
EMBED(ia32sig);
EMBED(ia32thr);
EMBED(ia32time);
EMBED(ia32net);
EMBED(ia32ipc);
EMBED(ia32misc);
EMBED(ia32dbg);
EMBED(ia32dyn);
EMBED(ia32interp);

/* Write @len bytes of a program to @path. */
static long program_file(const char *path, const void *image, long len)
{
	const char *p = image;
	long fd;
	long n;

	S1(SYS_unlink, path);
	fd = S3(SYS_open, path, O_WRONLY | O_CREAT | O_TRUNC, 0755);
	if (fd < 0)
		return fd;
	while (len > 0)
	{
		n = S3(SYS_write, fd, p, len);
		if (n <= 0)
			break;
		p += n;
		len -= n;
	}
	S1(SYS_close, fd);
	return len == 0 ? 0 : -EIO;
}

/* Run it: its wait status, or -errno. A failed exec exits with its errno. */
static long program_status(const char *path, char *const argv[],
			   char *const envp[])
{
	int status;
	long pid = rt_fork();
	long r;

	if (pid < 0)
		return pid;
	if (pid == 0)
	{
		r = S3(SYS_execve, path, argv, envp);
		rt_exit((int)-r);
	}
	r = conf_child_status(pid, &status, WAIT_MS);
	return r < 0 ? r : status;
}

/* A new program sees nothing of what the kernel had in the registers. */
int x86_exec_registers(void)
{
	char *argv[] = { "regs64", 0 };

	EXPECT(program_file("regs64", conf_regs64,
			    conf_regs64_end - conf_regs64), 0);
	EXPECT(program_status("regs64", argv, 0), 0);
	S1(SYS_unlink, "regs64");
	return CONF_PASS;
}

#define PROGRAM(name)                                                        \
	program_file(#name, conf_##name, conf_##name##_end - conf_##name)

/*
 * 0 where the kernel has the CPU to itself. ENOSYS, a TCONF, on IR0 hosted,
 * which runs on another one and has the native ABI only.
 */
static long ia32_supported(void)
{
	return S3(SYS_modify_ldt, 0, 0, 0);
}

/* A part of x86/ia32.c, which prints the line of the check that failed. */
static long ia32_run(char *part, char *arg)
{
	char *argv[] = { "ia32", part, arg, 0 };
	char *envp[] = { "NAME=value", 0 };
	long r = PROGRAM(ia32);

	if (r == 0)
		r = PROGRAM(regs64);
	if (r == 0)
		r = program_status("ia32", argv, envp);
	S1(SYS_unlink, "ia32");
	S1(SYS_unlink, "regs64");
	return r;
}

/* write, brk, mmap2, open, read, stat64 and the stack a program starts with. */
int x86_ia32_static(void)
{
	EXPECT(ia32_supported(), 0);
	EXPECT(ia32_run("basic", "arg"), 0);
	return CONF_PASS;
}

/* Every register at 0, those of 64-bit code too, and flat segments. */
int x86_ia32_start(void)
{
	EXPECT(ia32_supported(), 0);
	EXPECT(ia32_run("start", 0), 0);
	return CONF_PASS;
}

/* All of them but RSP, in the order int80_regs() goes through. */
struct regs80
{
	unsigned long ax, bx, cx, dx, si, di, bp;
	unsigned long r[8];
};

/* int $0x80 with the registers of @regs, which it leaves there after. */
void int80_regs(struct regs80 *regs);

/* A part of x86/<name>.c. */
#define PART_OF(name, part)                                                  \
	program_part(#name, conf_##name, conf_##name##_end - conf_##name, part)

static long program_part(char *name, const void *image, long len, char *part)
{
	char *argv[] = { name, part, 0 };
	long r = program_file(name, image, len);

	if (r == 0)
		r = program_status(name, argv, 0);
	S1(SYS_unlink, name);
	return r;
}

/* The struct sigaction of i386, and what of its flags is shown. */
int x86_ia32_sigaction(void)
{
	EXPECT(ia32_supported(), 0);
	EXPECT(PART_OF(ia32sig, "action"), 0);
	return CONF_PASS;
}

/* The two frames of i386, and every register back after each. */
int x86_ia32_signal_frames(void)
{
	EXPECT(ia32_supported(), 0);
	EXPECT(PART_OF(ia32sig, "frames"), 0);
	return CONF_PASS;
}

/* What a handler writes in its frame is what the program goes on with. */
int x86_ia32_signal_edit(void)
{
	EXPECT(ia32_supported(), 0);
	EXPECT(PART_OF(ia32sig, "edit"), 0);
	return CONF_PASS;
}

/* siginfo_t of a fault, of rt_sigqueueinfo(2) and of a child. */
int x86_ia32_siginfo(void)
{
	EXPECT(ia32_supported(), 0);
	EXPECT(PART_OF(ia32sig, "siginfo"), 0);
	return CONF_PASS;
}

int x86_ia32_sigaltstack(void)
{
	EXPECT(ia32_supported(), 0);
	EXPECT(PART_OF(ia32sig, "altstack"), 0);
	return CONF_PASS;
}

/* Forged frames: selectors, flags, addresses and FP state. */
int x86_ia32_signal_hostile(void)
{
	EXPECT(ia32_supported(), 0);
	EXPECT(PART_OF(ia32sig, "hostile"), 0);
	return CONF_PASS;
}

/* exit_group(7) if it runs as 32-bit code for SIGUSR1. */
extern const unsigned char handler32[], handler32_end[];
__asm__(".pushsection .rodata\n"
	".code32\n"
	"handler32:\n"
	"	mov $1, %ebx\n"
	"	cmp $10, %eax\n"
	"	jne 1f\n"
	"	mov %cs, %edx\n"
	"	cmp $0x23, %edx\n"
	"	jne 1f\n"
	"	push %edx\n"
	"	pop %ecx\n"
	"	cmp %edx, %ecx\n"
	"	jne 1f\n"
	"	mov $7, %ebx\n"
	"1:	mov $252, %eax\n"
	"	int $0x80\n"
	"handler32_end:\n"
	".code64\n"
	".popsection\n");

/*
 * The call that sets a handler says what code it is, not the program: a
 * 64-bit one may have a handler of i386, on a stack that one reaches. On its
 * own, past 4 GiB, there is no place for the frame.
 */
int x86_ia32_handler_of_64bit(void)
{
	int onstack;
	int status;
	long pid;

	EXPECT(ia32_supported(), 0);
	for (onstack = 0; onstack < 2; onstack++)
	{
		OK(pid, rt_fork());
		if (pid == 0)
		{
			char *low = (char *)S6(SYS_mmap, 0x10000000, 0x4000, 7,
					       MAP_PRIVATE | MAP_ANONYMOUS |
						       MAP_FIXED,
					       -1, 0);
			unsigned int *act = (unsigned int *)low;
			struct regs80 r = { .ax = 174, .bx = SIGUSR1,
					    .cx = (unsigned long)low, .si = 8 };
			stack_t ss = { .ss_sp = low + 0x2000,
				       .ss_size = 0x2000 };

			memcpy(low + 0x1000, handler32,
			       (size_t)(handler32_end - handler32));
			act[0] = (unsigned int)(unsigned long)low + 0x1000;
			act[1] = onstack ? SA_ONSTACK : 0;
			S2(SYS_sigaltstack, &ss, 0);
			int80_regs(&r);
			if (r.ax != 0)
				rt_exit(2);
			S2(SYS_kill, S0(SYS_getpid), SIGUSR1);
			rt_exit(3);
		}
		EXPECT(conf_child_status(pid, &status, WAIT_MS), pid);
		if (onstack)
			EXPECT(status, 7 << 8);
		else
			EXPECT(status, SIGSEGV);
	}
	return CONF_PASS;
}

/* Threads with a TLS of their own, by clone(2) and clone3(2). */
int x86_ia32_threads(void)
{
	EXPECT(ia32_supported(), 0);
	EXPECT(PART_OF(ia32thr, "clone"), 0);
	return CONF_PASS;
}

int x86_ia32_clone_bad_tls(void)
{
	EXPECT(ia32_supported(), 0);
	EXPECT(PART_OF(ia32thr, "clone-bad"), 0);
	return CONF_PASS;
}

/* futex(2) with a time of 32 bits, and futex_time64(2). */
int x86_ia32_futex(void)
{
	EXPECT(ia32_supported(), 0);
	EXPECT(PART_OF(ia32thr, "futex"), 0);
	return CONF_PASS;
}

/* The robust list of i386, and lists that go nowhere. */
int x86_ia32_robust_list(void)
{
	EXPECT(ia32_supported(), 0);
	EXPECT(PART_OF(ia32thr, "robust"), 0);
	return CONF_PASS;
}

/* Each call with a time, in its version of 32 bits and in that of 64. */
int x86_ia32_clocks(void)
{
	EXPECT(ia32_supported(), 0);
	EXPECT(PART_OF(ia32time, "clocks"), 0);
	return CONF_PASS;
}

int x86_ia32_sleep(void)
{
	EXPECT(ia32_supported(), 0);
	EXPECT(PART_OF(ia32time, "sleep"), 0);
	EXPECT(PART_OF(ia32time, "stopped"), 0);
	return CONF_PASS;
}

int x86_ia32_timers(void)
{
	EXPECT(ia32_supported(), 0);
	EXPECT(PART_OF(ia32time, "timers"), 0);
	return CONF_PASS;
}

int x86_ia32_select_poll(void)
{
	EXPECT(ia32_supported(), 0);
	EXPECT(PART_OF(ia32time, "poll"), 0);
	return CONF_PASS;
}

int x86_ia32_usage(void)
{
	EXPECT(ia32_supported(), 0);
	EXPECT(PART_OF(ia32time, "usage"), 0);
	return CONF_PASS;
}

int x86_ia32_utimes(void)
{
	EXPECT(ia32_supported(), 0);
	EXPECT(PART_OF(ia32time, "utimes"), 0);
	return CONF_PASS;
}

int x86_ia32_ipc_times(void)
{
	EXPECT(ia32_supported(), 0);
	EXPECT(PART_OF(ia32time, "ipc"), 0);
	return CONF_PASS;
}

/* The socket calls: x86/ia32net.c. */
int x86_ia32_sock_msg(void)
{
	EXPECT(ia32_supported(), 0);
	EXPECT(PART_OF(ia32net, "msg"), 0);
	return CONF_PASS;
}

int x86_ia32_sock_control(void)
{
	EXPECT(ia32_supported(), 0);
	EXPECT(PART_OF(ia32net, "control"), 0);
	return CONF_PASS;
}

int x86_ia32_sock_mmsg(void)
{
	EXPECT(ia32_supported(), 0);
	EXPECT(PART_OF(ia32net, "mmsg"), 0);
	return CONF_PASS;
}

int x86_ia32_sockopt(void)
{
	EXPECT(ia32_supported(), 0);
	EXPECT(PART_OF(ia32net, "sockopt"), 0);
	return CONF_PASS;
}

int x86_ia32_socketcall(void)
{
	EXPECT(ia32_supported(), 0);
	EXPECT(PART_OF(ia32net, "socketcall"), 0);
	return CONF_PASS;
}

int x86_ia32_ifreq(void)
{
	EXPECT(ia32_supported(), 0);
	EXPECT(PART_OF(ia32net, "ifreq"), 0);
	return CONF_PASS;
}

/* System V IPC, statfs, record locks and limits: x86/ia32ipc.c. */
int x86_ia32_sysv_sem(void)
{
	EXPECT(ia32_supported(), 0);
	EXPECT(PART_OF(ia32ipc, "sem"), 0);
	return CONF_PASS;
}

int x86_ia32_sysv_msg(void)
{
	EXPECT(ia32_supported(), 0);
	EXPECT(PART_OF(ia32ipc, "msg"), 0);
	return CONF_PASS;
}

int x86_ia32_sysv_shm(void)
{
	EXPECT(ia32_supported(), 0);
	EXPECT(PART_OF(ia32ipc, "shm"), 0);
	return CONF_PASS;
}

int x86_ia32_statfs(void)
{
	EXPECT(ia32_supported(), 0);
	EXPECT(PART_OF(ia32ipc, "statfs"), 0);
	return CONF_PASS;
}

int x86_ia32_locks(void)
{
	EXPECT(ia32_supported(), 0);
	EXPECT(PART_OF(ia32ipc, "locks"), 0);
	return CONF_PASS;
}

int x86_ia32_limits(void)
{
	EXPECT(ia32_supported(), 0);
	EXPECT(PART_OF(ia32ipc, "limits"), 0);
	return CONF_PASS;
}

/* Calls that are the same in both ABIs, or almost: x86/ia32misc.c. */
int x86_ia32_misc_task(void)
{
	EXPECT(ia32_supported(), 0);
	EXPECT(PART_OF(ia32misc, "task"), 0);
	return CONF_PASS;
}

int x86_ia32_misc_files(void)
{
	EXPECT(ia32_supported(), 0);
	EXPECT(PART_OF(ia32misc, "files"), 0);
	EXPECT(PART_OF(ia32misc, "openat2"), 0);
	return CONF_PASS;
}

int x86_ia32_misc_ldt(void)
{
	EXPECT(ia32_supported(), 0);
	EXPECT(PART_OF(ia32misc, "ldt"), 0);
	return CONF_PASS;
}

int x86_ia32_seccomp(void)
{
	EXPECT(ia32_supported(), 0);
	EXPECT(PART_OF(ia32misc, "seccomp"), 0);
	EXPECT(PART_OF(ia32misc, "strict"), 0);
	EXPECT(PART_OF(ia32misc, "listener"), 0);
	return CONF_PASS;
}

/* No mapping and no buffer past 4 GiB, by the calls of either ABI. */
int x86_ia32_address_limit(void)
{
	EXPECT(ia32_supported(), 0);
	EXPECT(ia32_run("limit", 0), 0);
	return CONF_PASS;
}

/* fork, waitpid and execve, to a 64-bit program and to a 32-bit one. */
int x86_ia32_children(void)
{
	EXPECT(ia32_supported(), 0);
	EXPECT(ia32_run("child", 0), 0);
	return CONF_PASS;
}

/* ET_DYN, and an interpreter: both where a 32-bit program reaches. */
int x86_ia32_interpreter(void)
{
	char *argv[] = { "ia32dyn", 0 };

	EXPECT(ia32_supported(), 0);
	EXPECT(PROGRAM(ia32dyn), 0);
	EXPECT(PROGRAM(ia32interp), 0);
	EXPECT(program_status("ia32dyn", argv, 0), 0);
	EXPECT(program_status("ia32interp", argv, 0), 0);
	/* One of the other ABI is no library of this program. */
	EXPECT(program_file("ia32interp", conf_regs64,
			    conf_regs64_end - conf_regs64), 0);
	EXPECT(program_status("ia32dyn", argv, 0), ELIBBAD << 8);
	S1(SYS_unlink, "ia32dyn");
	S1(SYS_unlink, "ia32interp");
	return CONF_PASS;
}

/* Bytes of x86/ia32.c changed, and how its exec ends. */
struct bad_elf
{
	unsigned int off;
	unsigned int size;
	unsigned int value;
	int err;	/* of execve(2); 0: the program dies of a signal */
};

#define PHDR32(n, field) (52 + (n) * 32 + (field))

/* A 32-bit file whose headers lie: refused, or fatal to its program only. */
int x86_ia32_bad_elf(void)
{
	static const struct bad_elf bad[] = {
		{ 4, 1, 2, ENOEXEC },			/* class: 64 bits */
		{ 4, 1, 3, ENOEXEC },			/* class: none */
		{ 16, 2, 1, ENOEXEC },			/* a relocatable */
		{ 18, 2, 62, ENOEXEC },			/* x32 */
		{ 18, 2, 40, ENOEXEC },			/* ARM */
		{ 28, 4, 0xfffffff0U, ENOEXEC },	/* e_phoff */
		{ 42, 2, 56, ENOEXEC },			/* e_phentsize */
		{ 44, 2, 0, ENOEXEC },			/* e_phnum */
		{ 44, 2, 0xffff, ENOEXEC },
		{ 24, 4, 0xfffffff0U, 0 },		/* e_entry */
		{ 24, 4, 0, 0 },
		{ PHDR32(1, 8), 4, 0xfffff000U, 0 },	/* p_vaddr */
		{ PHDR32(1, 8), 4, 0xffffd000U, 0 },
		{ PHDR32(1, 8), 4, 0, 0 },
		{ PHDR32(1, 4), 4, 0x1001, 0 },		/* p_offset */
		{ PHDR32(1, 20), 4, 0xffffffffU, 0 },	/* p_memsz */
		{ PHDR32(1, 16), 4, 0xffffffffU, 0 },	/* p_filesz */
	};
	char *argv[] = { "ia32", "start", 0 };
	unsigned int i;

	EXPECT(ia32_supported(), 0);
	for (i = 0; i < sizeof(bad) / sizeof(bad[0]); i++)
	{
		long fd;
		long status;

		EXPECT(PROGRAM(ia32), 0);
		OK(fd, S3(SYS_open, "ia32", O_WRONLY, 0));
		EXPECT(S4(SYS_pwrite64, fd, &bad[i].value, bad[i].size,
			  bad[i].off), bad[i].size);
		EXPECT(S1(SYS_close, fd), 0);
		status = program_status("ia32", argv, 0);
		if (bad[i].err)
			EXPECT(status, bad[i].err << 8);
		else
			CHECK(status > 0 && (status & 0x7f) != 0);
	}
	/* The program headers are not there. */
	EXPECT(PROGRAM(ia32), 0);
	EXPECT(S2(SYS_truncate, "ia32", 70), 0);
	EXPECT(program_status("ia32", argv, 0), ENOEXEC << 8);
	S1(SYS_unlink, "ia32");
	return CONF_PASS;
}

__asm__(".text\n"
	"int80_regs:\n"
	"	push %rbx\n"
	"	push %rbp\n"
	"	push %r12\n"
	"	push %r13\n"
	"	push %r14\n"
	"	push %r15\n"
	"	push %rdi\n"
	"	mov %rdi, %rax\n"
	"	mov 8(%rax), %rbx\n"
	"	mov 16(%rax), %rcx\n"
	"	mov 24(%rax), %rdx\n"
	"	mov 32(%rax), %rsi\n"
	"	mov 40(%rax), %rdi\n"
	"	mov 48(%rax), %rbp\n"
	"	mov 56(%rax), %r8\n"
	"	mov 64(%rax), %r9\n"
	"	mov 72(%rax), %r10\n"
	"	mov 80(%rax), %r11\n"
	"	mov 88(%rax), %r12\n"
	"	mov 96(%rax), %r13\n"
	"	mov 104(%rax), %r14\n"
	"	mov 112(%rax), %r15\n"
	"	mov (%rax), %rax\n"
	"	int $0x80\n"
	"	push %rax\n"
	"	mov 8(%rsp), %rax\n"
	"	mov %rbx, 8(%rax)\n"
	"	mov %rcx, 16(%rax)\n"
	"	mov %rdx, 24(%rax)\n"
	"	mov %rsi, 32(%rax)\n"
	"	mov %rdi, 40(%rax)\n"
	"	mov %rbp, 48(%rax)\n"
	"	mov %r8, 56(%rax)\n"
	"	mov %r9, 64(%rax)\n"
	"	mov %r10, 72(%rax)\n"
	"	mov %r11, 80(%rax)\n"
	"	mov %r12, 88(%rax)\n"
	"	mov %r13, 96(%rax)\n"
	"	mov %r14, 104(%rax)\n"
	"	mov %r15, 112(%rax)\n"
	"	pop (%rax)\n"
	"	pop %rdi\n"
	"	pop %r15\n"
	"	pop %r14\n"
	"	pop %r13\n"
	"	pop %r12\n"
	"	pop %rbp\n"
	"	pop %rbx\n"
	"	ret\n");

/* The registers of a call whose upper halves are all junk. */
static struct regs80 junk_call(unsigned long nr, unsigned long a,
			       unsigned long b, unsigned long c)
{
	struct regs80 regs;
	int i;

	regs.ax = HIGH_JUNK | nr;
	regs.bx = HIGH_JUNK | (unsigned int)a;
	regs.cx = HIGH_JUNK | (unsigned int)b;
	regs.dx = HIGH_JUNK | (unsigned int)c;
	regs.si = HIGH_JUNK;
	regs.di = HIGH_JUNK;
	regs.bp = HIGH_JUNK;
	for (i = 0; i < 8; i++)
		regs.r[i] = HIGH_JUNK + 0x11 * (unsigned long)(i + 1);
	return regs;
}

/* What it returns; the other registers are to come back whole. */
static long int80_junk(unsigned long nr, unsigned long a, unsigned long b,
		       unsigned long c, int *kept)
{
	struct regs80 before = junk_call(nr, a, b, c);
	struct regs80 after = before;

	int80_regs(&after);
	*kept = rt_memeq((char *)&before + sizeof(before.ax),
			 (char *)&after + sizeof(after.ax),
			 sizeof(before) - sizeof(before.ax));
	return (long)after.ax;
}

/*
 * A filter tells the int $0x80 of 64-bit code by its architecture, with the
 * halves the kernel uses: there is no number that goes round it.
 */
int x86_int80_seccomp(void)
{
	static struct sock_filter f[] = {
		BPF_STMT(BPF_LD | BPF_W | BPF_ABS, 4),
		BPF_JUMP(BPF_JMP | BPF_JEQ | BPF_K, AUDIT_I386, 0, 7),
		BPF_STMT(BPF_LD | BPF_W | BPF_ABS, 0),
		BPF_JUMP(BPF_JMP | BPF_JEQ | BPF_K, NR32_GETPPID, 0, 5),
		BPF_STMT(BPF_LD | BPF_W | BPF_ABS, 16),
		BPF_JUMP(BPF_JMP | BPF_JEQ | BPF_K, 0x7777, 0, 3),
		BPF_STMT(BPF_LD | BPF_W | BPF_ABS, 20),
		BPF_JUMP(BPF_JMP | BPF_JEQ | BPF_K, 0, 0, 1),
		BPF_STMT(BPF_RET | BPF_K, SECCOMP_RET_ERRNO | 77),
		BPF_STMT(BPF_RET | BPF_K, SECCOMP_RET_ALLOW),
	};
	struct sock_fprog prog = { sizeof(f) / sizeof(f[0]), f };
	int kept = 0;

	EXPECT(ia32_supported(), 0);
	EXPECT(S5(SYS_prctl, PR_SET_NO_NEW_PRIVS, 1, 0, 0, 0), 0);
	EXPECT(S3(SYS_seccomp, SECCOMP_SET_MODE_FILTER, 0, &prog), 0);
	EXPECT(int80_junk(NR32_GETPPID, 0x7777, 0, 0, &kept), -77);
	CHECK(kept);
	CHECK(int80_junk(NR32_GETPPID, 0x7778, 0, 0, &kept) > 0);
	CHECK(S1(SYS_getppid, 0x7777) > 0);
	return CONF_PASS;
}

/*
 * int $0x80 in 64-bit code: the number and the arguments are the low halves,
 * the structures those of i386, and nothing of that stays for the next call.
 */
int x86_int80_from_64bit(void)
{
	static struct { unsigned int base, len; } iov32[2];
	static char text[] = "ia32";
	static char buf[128];
	static char low_stat[96];
	char high_stat[96];
	struct { void *base; unsigned long len; } iov64 = { text, 4 };
	struct regs80 regs;
	long pid;
	long r;
	int fds[2];
	int kept = 0;
	int status = 0;
	unsigned int i;

	EXPECT(ia32_supported(), 0);
	/* This program is linked below 4 GiB; its stack is not. */
	CHECK((unsigned long)buf < 1UL << 32);
	CHECK((unsigned long)high_stat >= 1UL << 32);
	EXPECT(S1(SYS_pipe, fds), 0);
	EXPECT(int80_junk(NR32_WRITE, fds[1], (unsigned long)text, 4, &kept),
	       4);
	CHECK(kept);
	EXPECT(int80_junk(NR32_READ, fds[0], (unsigned long)buf, 4, &kept), 4);
	CHECK(kept && rt_memeq(buf, text, 4));

	iov32[0].base = (unsigned int)(unsigned long)text;
	iov32[0].len = 2;
	iov32[1].base = (unsigned int)(unsigned long)text + 2;
	iov32[1].len = 2;
	EXPECT(int80_junk(NR32_WRITEV, fds[1], (unsigned long)iov32, 2, &kept),
	       4);
	/* The SYSCALL after it is of the native ABI again. */
	EXPECT(S3(SYS_writev, fds[1], &iov64, 1), 4);
	EXPECT(S3(SYS_read, fds[0], buf, sizeof(buf)), 8);

	/* A pointer over 4 GiB is another one here: its page is not ours. */
	for (i = 0; i < sizeof(high_stat); i++)
		high_stat[i] = 0x5a;
	EXPECT(int80_junk(NR32_STAT64, (unsigned long)"/",
			  (unsigned long)low_stat, 0, &kept), 0);
	r = int80_junk(NR32_STAT64, (unsigned long)"/", 0xfffff000UL, 0, &kept);
	EXPECT(r, -EFAULT);
	EXPECT(S3(SYS_write, fds[1], text, 4), 4);
	EXPECT(int80_junk(NR32_READ, fds[0], 0xffffffffUL, 4, &kept), -EFAULT);
	for (i = 0; i < sizeof(high_stat); i++)
		CHECK(high_stat[i] == 0x5a);

	/* A number past the table, with and without the junk. */
	EXPECT(int80_junk(0x7fffffff, 0, 0, 0, &kept), -ENOSYS);
	EXPECT(int80_junk(0xffffffff, 0, 0, 0, &kept), -ENOSYS);
	CHECK(kept);

	/* The mapping is one the 32-bit result can name. */
	regs = junk_call(NR32_MMAP2, 0, 4096, 3);
	regs.si |= 0x22;
	regs.di |= 0xffffffffUL;
	int80_regs(&regs);
	CHECK((long)regs.ax > 0 && regs.ax < 1UL << 32);
	*(volatile char *)regs.ax = 1;
	EXPECT(S2(SYS_munmap, regs.ax, 4096), 0);

	pid = int80_junk(NR32_FORK, 0, 0, 0, &kept);
	if (pid == 0)
		rt_exit(kept && S0(SYS_getppid) > 0 ? 0 : 1);
	CHECK(pid > 0);
	EXPECT(conf_child_status(pid, &status, WAIT_MS), pid);
	EXPECT(status, 0);
	S1(SYS_close, fds[0]);
	S1(SYS_close, fds[1]);
	return CONF_PASS;
}

/* struct ptrace_syscall_info. */
struct stop_info
{
	unsigned char op;
	unsigned char pad[3];
	unsigned int arch;
	unsigned long ip;
	unsigned long sp;
	unsigned long u[8];	/* the number and arguments, or the result */
};

static long pt_call(long request, long pid, long addr, void *data)
{
	return S4(SYS_ptrace, request, pid, addr, data);
}

/*
 * A tracer sees the calls of i386 with their own numbers and architecture,
 * and what it writes to them is cut to 32 bits like the rest.
 */
int x86_ia32_ptrace(void)
{
	char *argv[] = { "ia32", "start", 0 };
	unsigned long regs[PTREG_COUNT];
	struct stop_info info;
	int saw_native = 0;
	int skipped = 0;
	int saw_exit = 0;
	int status = 0;
	int i;
	long pid;

	EXPECT(ia32_supported(), 0);
	EXPECT(PROGRAM(ia32), 0);
	pid = rt_fork();
	CHECK(pid >= 0);
	if (pid == 0)
	{
		S4(SYS_ptrace, 0, 0, 0, 0);
		S2(SYS_kill, S0(SYS_getpid), SIGSTOP);
		S3(SYS_execve, "ia32", argv, 0);
		rt_exit(126);
	}
	EXPECT(conf_child_status(pid, &status, WAIT_MS), pid);
	EXPECT(pt_call(PT_SETOPTIONS_, pid, 0, (void *)PT_O_SYSGOOD), 0);
	for (i = 0; i < 64; i++)
	{
		EXPECT(pt_call(PT_SYSCALL_, pid, 0, 0), 0);
		EXPECT(conf_child_status(pid, &status, WAIT_MS), pid);
		if ((status & 0xff) != 0x7f)
			break;
		if (status >> 8 != (SIGTRAP | 0x80))
			continue;
		CHECK(pt_call(PT_GET_SYSCALL_INFO_, pid, sizeof(info), &info) >
		      0);
		if (info.op == PT_ENTRY && info.arch == AUDIT_X86_64)
			saw_native = 1;
		if (skipped == 1 && info.op == PT_EXIT)
		{
			EXPECT(info.arch, AUDIT_I386);
			EXPECT(info.u[0], -ENOSYS);
			skipped = 2;
		}
		if (info.op != PT_ENTRY || info.arch != AUDIT_I386)
			continue;
		CHECK(info.ip < 1UL << 32 && info.sp < 1UL << 32);
		EXPECT(pt_call(PT_GETREGS_, pid, 0, regs), 0);
		if (info.u[0] == NR32_WRITE)
		{
			EXPECT(info.u[1], 1);
			EXPECT(info.u[3], 10);
			/* -1 of 32 bits skips the call. */
			regs[PTREG_ORIG_RAX] = 0xffffffffUL;
			skipped = 1;
		}
		else if (info.u[0] == NR32_EXIT_GROUP)
		{
			regs[PTREG_RBX] = HIGH_JUNK | 42;
			saw_exit = 1;
		}
		EXPECT(pt_call(PT_SETREGS_, pid, 0, regs), 0);
	}
	CHECK(saw_native && skipped == 2 && saw_exit);
	EXPECT(status, 42 << 8);
	S1(SYS_unlink, "ia32");
	return CONF_PASS;
}

/* A debugger that is an i386 program, and /proc/self/auxv: x86/ia32dbg.c. */
int x86_ia32_tracer(void)
{
	EXPECT(ia32_supported(), 0);
	EXPECT(PART_OF(ia32dbg, "tracer"), 0);
	return CONF_PASS;
}

int x86_ia32_debugger(void)
{
	EXPECT(ia32_supported(), 0);
	EXPECT(PART_OF(ia32dbg, "debugger"), 0);
	return CONF_PASS;
}

int x86_ia32_auxv(void)
{
	EXPECT(ia32_supported(), 0);
	EXPECT(PART_OF(ia32dbg, "auxv"), 0);
	return CONF_PASS;
}

/* struct user_regs_struct of i386, in words, and what ia32dbg.c puts there. */
enum
{
	R32_EBX, R32_ECX, R32_EDX, R32_ESI, R32_EDI, R32_EBP, R32_EAX, R32_DS,
	R32_ES, R32_FS, R32_GS, R32_ORIG_EAX, R32_EIP, R32_CS, R32_EFLAGS,
	R32_ESP, R32_SS, R32_COUNT,
};

static int known_regs32(const unsigned int *r)
{
	CHECK(r[R32_EBX] == 0x11223344 && r[R32_ECX] == 0x81020304 &&
	      r[R32_EDX] == 0x55667788 && r[R32_ESI] == 0x99aabbcc);
	CHECK(r[R32_EDI] == 0xddeeff00 && r[R32_EBP] == 0xf1f2f3f4 &&
	      r[R32_EAX] == 0x7f7e7d7c);
	CHECK(r[R32_CS] == 0x23 && r[R32_SS] == 0x2b && r[R32_DS] == 0x2b &&
	      r[R32_ES] == 0x2b);
	return 0;
}

static long regset(long request, long pid, void *regs, unsigned long len)
{
	struct iovec iov = { regs, len };
	long ret = pt_call(request, pid, NT_PRSTATUS, &iov);

	return ret < 0 ? ret : (long)iov.iov_len;
}

/*
 * A 64-bit debugger gets the regset of the code that runs, of 68 bytes, and
 * with PTRACE_GETREGS its own (Linux task_user_regset_view()). What it writes
 * leaves the program in ring 3 and without I/O privileges.
 */
int x86_ia32_regset(void)
{
	char *argv[] = { "ia32dbg", "trap", 0 };
	unsigned long native[PTREG_COUNT];
	unsigned int regs[R32_COUNT + 1];
	unsigned int bad[R32_COUNT];
	int status = 0;
	int i;
	long pid;

	EXPECT(ia32_supported(), 0);
	EXPECT(PROGRAM(ia32dbg), 0);
	pid = rt_fork();
	CHECK(pid >= 0);
	if (pid == 0)
	{
		S3(SYS_execve, "ia32dbg", argv, 0);
		rt_exit(126);
	}
	EXPECT(conf_child_status(pid, &status, WAIT_MS), pid);
	EXPECT(status, SIGTRAP << 8 | 0x7f);

	regs[R32_COUNT] = 0x5a5a5a5a;
	EXPECT(regset(PT_GETREGSET_, pid, regs, sizeof(regs)), 68);
	EXPECT(known_regs32(regs), 0);
	EXPECT(regs[R32_COUNT], 0x5a5a5a5a);
	EXPECT(regset(PT_GETREGSET_, pid, regs, 8), 8);
	EXPECT(pt_call(PT_GETREGS_, pid, 0, native), 0);
	EXPECT(native[PTREG_RBX], 0x11223344);
	EXPECT(native[PTREG_CS], 0x23);

	/* Selectors of the kernel, and no code segment. */
	for (i = 0; i < R32_COUNT; i++)
		bad[i] = regs[i];
	bad[R32_CS] = 0x8;
	EXPECT(regset(PT_SETREGSET_, pid, bad, sizeof(bad)), -EIO);
	bad[R32_CS] = 0;
	EXPECT(regset(PT_SETREGSET_, pid, bad, sizeof(bad)), -EIO);
	bad[R32_CS] = regs[R32_CS];
	bad[R32_GS] = 0x10;
	EXPECT(regset(PT_SETREGSET_, pid, bad, sizeof(bad)), -EIO);

	/* IOPL does not go through, IF stays, and no high half is left. */
	regs[R32_EFLAGS] = 0x00003000;
	regs[R32_EBX] = 42;
	regs[R32_ESI] = 0xffffffff;
	EXPECT(regset(PT_SETREGSET_, pid, regs, 68), 68);
	EXPECT(pt_call(PT_GETREGS_, pid, 0, native), 0);
	EXPECT(native[PTREG_EFLAGS] & 0x3200, 0x200);
	EXPECT(native[PTREG_RSI], 0xffffffffUL);
	EXPECT(native[PTREG_RBX], 42);

	EXPECT(pt_call(PT_CONT_, pid, 0, 0), 0);
	EXPECT(conf_child_status(pid, &status, WAIT_MS), pid);
	EXPECT(status, 42 << 8);
	S1(SYS_unlink, "ia32dbg");
	return CONF_PASS;
}

/* The notes of a core of 32 bits that a debugger needs. */
struct notes32
{
	const unsigned int *prstatus;
	const unsigned int *prpsinfo;
	const unsigned int *auxv;
	const unsigned int *file;
	const unsigned int *fpregs;
	unsigned long auxv_len;
};

static int core32_notes(struct notes32 *n, const unsigned char *at,
			const unsigned char *end)
{
	while (at + sizeof(Elf32_Nhdr) <= end)
	{
		const Elf32_Nhdr *nh = (const Elf32_Nhdr *)at;
		const unsigned int *desc = (const unsigned int *)
			(at + sizeof(*nh) + ((nh->n_namesz + 3) & ~3U));

		at = (const unsigned char *)desc + ((nh->n_descsz + 3) & ~3U);
		CHECK(at <= end);
		switch (nh->n_type)
		{
		case NT_PRSTATUS:
			EXPECT(nh->n_descsz, 144);
			n->prstatus = desc;
			break;
		case NT_PRPSINFO:
			EXPECT(nh->n_descsz, 124);
			n->prpsinfo = desc;
			break;
		case NT_FPREGSET:
			EXPECT(nh->n_descsz, 108);
			n->fpregs = desc;
			break;
		case NT_AUXV:
			n->auxv = desc;
			n->auxv_len = nh->n_descsz;
			break;
		case NT_FILE:
			n->file = desc;
			break;
		default:
			break;
		}
	}
	CHECK(n->prstatus && n->prpsinfo && n->auxv && n->file && n->fpregs);
	return 0;
}

/* The core of an i386 program is an ELF of 32 bits with notes of i386. */
int x86_ia32_core_dump(void)
{
	static unsigned char head[8192] __attribute__((aligned(8)));
	const Elf32_Ehdr *eh = (const Elf32_Ehdr *)head;
	const Elf32_Phdr *ph = (const Elf32_Phdr *)(head + 52);
	char *argv[] = { "ia32dbg", "crash", 0 };
	struct rlimit rl = { RLIM_INFINITY, RLIM_INFINITY };
	struct notes32 n = { 0 };
	const unsigned int *regs;
	unsigned char ud2[2] = { 0, 0 };
	int status;
	long len;
	long pid;
	long fd;
	int i;

	EXPECT(ia32_supported(), 0);
	if (!conf_guest)
		return CONF_TCONF;	/* its core(5) may be a pipe */
	EXPECT(PROGRAM(ia32dbg), 0);
	S1(SYS_unlink, "core");
	pid = rt_fork();
	CHECK(pid >= 0);
	if (pid == 0)
	{
		if (S4(SYS_prlimit64, 0, RLIMIT_CORE, &rl, 0) != 0)
			rt_exit(100);
		S3(SYS_execve, "ia32dbg", argv, 0);
		rt_exit(126);
	}
	EXPECT(conf_child_status(pid, &status, WAIT_MS), pid);
	EXPECT(status, SIGILL | 0x80);
	OK(fd, S3(SYS_open, "core", O_RDONLY, 0));
	OK(len, S3(SYS_read, fd, head, sizeof(head)));

	EXPECT(eh->e_ident[EI_CLASS], ELFCLASS32);
	EXPECT(eh->e_type, ET_CORE);
	EXPECT(eh->e_machine, EM_386);
	EXPECT(eh->e_phoff, 52);
	EXPECT(eh->e_ehsize, 52);
	EXPECT(eh->e_phentsize, 32);
	CHECK(eh->e_phnum >= 3 && 52 + 32 * eh->e_phnum < (int)sizeof(head));
	EXPECT(ph[0].p_type, PT_NOTE);
	CHECK((long)ph[0].p_offset + (long)ph[0].p_filesz <= len);
	EXPECT(core32_notes(&n, head + ph[0].p_offset,
			    head + ph[0].p_offset + ph[0].p_filesz), 0);

	EXPECT(n.prstatus[0], SIGILL);
	EXPECT(n.prstatus[6], pid);
	regs = n.prstatus + 18;
	EXPECT(known_regs32(regs), 0);
	EXPECT(n.prstatus[35], 1);
	EXPECT(n.prpsinfo[3], pid);
	CHECK(rt_memeq(&n.prpsinfo[7], "ia32dbg", 8));
	CHECK(rt_memeq(&n.prpsinfo[11], "ia32dbg crash", 14));
	/* One mapping of the file or more, and pages of 4 KiB. */
	CHECK(n.file[0] >= 1 && n.file[0] < 16);
	EXPECT(n.file[1], 4096);
	CHECK(n.file[2] >= 0x10000 && n.file[3] > n.file[2]);
	for (i = 0; n.auxv[i] && n.auxv[i] != AT_PAGESZ; i += 2)
		;
	EXPECT(n.auxv[i + 1], 4096);
	EXPECT(n.auxv[n.auxv_len / 4 - 2], AT_NULL);
	/* FLD1: the top is 7, and 1.0 there. */
	EXPECT(n.fpregs[1] & 0x3800, 0x3800);
	EXPECT(n.fpregs[2] & 0xffff, 0x3fff);
	EXPECT(n.fpregs[8], 0x80000000U);

	/* The segment of EIP has the instruction. */
	for (i = 1; i < eh->e_phnum; i++)
	{
		EXPECT(ph[i].p_type, PT_LOAD);
		if (regs[R32_EIP] < ph[i].p_vaddr ||
		    regs[R32_EIP] - ph[i].p_vaddr >= ph[i].p_memsz)
			continue;
		CHECK(ph[i].p_flags & PF_X);
		if (regs[R32_EIP] - ph[i].p_vaddr >= ph[i].p_filesz)
			break;	/* text is not dumped past its first page */
		EXPECT(S4(SYS_pread64, fd, ud2, 2,
			  ph[i].p_offset + regs[R32_EIP] - ph[i].p_vaddr), 2);
		CHECK(ud2[0] == 0x0f && ud2[1] == 0x0b);
		break;
	}
	CHECK(i < eh->e_phnum);
	S1(SYS_close, fd);
	S1(SYS_unlink, "core");
	S1(SYS_unlink, "ia32dbg");
	return CONF_PASS;
}

/*
 * ORIG_RAX is the call at its entry stop: a tracer that writes another number
 * there has that call run, and none for -1.
 */
int x86_ptrace_call_number(void)
{
	unsigned long regs[PTREG_COUNT];
	int status = 0;
	int step;
	long pid = rt_fork();

	CHECK(pid >= 0);
	if (pid == 0)
	{
		S4(SYS_ptrace, 0, 0, 0, 0);
		S2(SYS_kill, S0(SYS_getpid), SIGSTOP);
		if (S0(SYS_getppid) != -ENOSYS)
			rt_exit(1);
		rt_exit(S0(SYS_getppid) == S0(SYS_getpid) ? 0 : 2);
	}
	EXPECT(conf_child_status(pid, &status, WAIT_MS), pid);
	EXPECT(pt_call(PT_SETOPTIONS_, pid, 0, (void *)PT_O_SYSGOOD), 0);
	/* The two calls, in and out. */
	for (step = 0; step < 4; step++)
	{
		EXPECT(pt_call(PT_SYSCALL_, pid, 0, 0), 0);
		EXPECT(conf_child_status(pid, &status, WAIT_MS), pid);
		EXPECT(status >> 8, SIGTRAP | 0x80);
		if (step % 2 != 0)
			continue;
		EXPECT(pt_call(PT_GETREGS_, pid, 0, regs), 0);
		EXPECT(regs[PTREG_ORIG_RAX], SYS_getppid);
		regs[PTREG_ORIG_RAX] = step == 0 ? -1UL : SYS_getpid;
		EXPECT(pt_call(PT_SETREGS_, pid, 0, regs), 0);
	}
	EXPECT(S4(SYS_ptrace, 7, pid, 0, 0), 0);
	EXPECT(conf_child_status(pid, &status, WAIT_MS), pid);
	EXPECT(status, 0);
	return CONF_PASS;
}

#define ERESTARTSYS_	512
#define NR_RT_SIGRETURN	15

static volatile int g_second;

static void on_second(int sig)
{
	g_second++;
}

/*
 * The frame says that the call to restart is exit_group and that it was
 * interrupted. A kernel that keeps the number of the call in the frame has it
 * right before RIP.
 */
static void forge_restart(int sig, siginfo_t *info, void *context)
{
	ucontext_t *uc = context;
	greg_t *greg = uc->uc_mcontext.gregs;
	unsigned long *word = __builtin_frame_address(0);

	for (; word + 1 < (unsigned long *)context; word++)
	{
		if (word[0] == SYS_kill &&
		    word[1] == (unsigned long)greg[REG_RIP])
			word[0] = SYS_exit_group;
	}
	greg[REG_RAX] = -ERESTARTSYS_;
	greg[REG_RDI] = 3;
	/* One that waits for the return, so that there is work on the way. */
	(void)S2(SYS_kill, S0(SYS_getpid), SIGUSR2);
}

/* 0 when the return from the handler is only that. */
static int forged_return(void)
{
	struct ksigaction old;

	rt_sigaction(SIGUSR2, on_second, SA_RESTART, &old);
	rt_sigaction(SIGUSR1, (void (*)(int))(uintptr_t)forge_restart, SA_SIGINFO, &old);
	S4(SYS_rt_sigaction, SIGUSR1, 0, &old, 8);
	old.mask = 1UL << (SIGUSR2 - 1);
	S4(SYS_rt_sigaction, SIGUSR1, &old, 0, 8);
	if (S2(SYS_kill, S0(SYS_getpid), SIGUSR1) != -ERESTARTSYS_)
		return 1;
	return g_second == 1 ? 0 : 2;
}

/*
 * A signal frame starts no system call again, whatever is written there: the
 * return from the handler leaves none to restart (Linux orig_ax -1).
 */
int x86_sigreturn_restarts_nothing(void)
{
	unsigned long regs[PTREG_COUNT];
	int in_sigreturn = 0;
	int seen = 0;
	int status = 0;
	int traced;
	int i;
	long pid;

	for (traced = 0; traced < 2; traced++)
	{
		pid = rt_fork();
		CHECK(pid >= 0);
		if (pid == 0)
		{
			if (traced)
			{
				S4(SYS_ptrace, 0, 0, 0, 0);
				S2(SYS_kill, S0(SYS_getpid), SIGSTOP);
			}
			rt_exit(forged_return());
		}
		EXPECT(conf_child_status(pid, &status, WAIT_MS), pid);
		if (!traced)
			EXPECT(status, 0);
	}
	EXPECT(pt_call(PT_SETOPTIONS_, pid, 0, (void *)PT_O_SYSGOOD), 0);
	for (i = 0; i < 64; i++)
	{
		int sig = status >> 8 & 0xff;

		if ((status & 0xff) != 0x7f)
			break;
		if (sig == SIGSTOP || sig == (SIGTRAP | 0x80))
			sig = 0;
		EXPECT(S4(SYS_ptrace, PT_SYSCALL_, pid, 0, sig), 0);
		EXPECT(conf_child_status(pid, &status, WAIT_MS), pid);
		if (status >> 8 != (SIGTRAP | 0x80))
			continue;
		EXPECT(pt_call(PT_GETREGS_, pid, 0, regs), 0);
		if (in_sigreturn)
		{
			EXPECT(regs[PTREG_ORIG_RAX], -1);
			seen++;
		}
		in_sigreturn = !in_sigreturn &&
			       regs[PTREG_ORIG_RAX] == NR_RT_SIGRETURN;
	}
	EXPECT(status, 0);
	EXPECT(seen, 2);
	return CONF_PASS;
}

/* A read that a stop interrupts goes on after it: int $0x80 runs again. */
int x86_ia32_restart(void)
{
	char *argv[] = { "ia32", "read", 0 };
	int status = 0;
	int fds[2];
	long pid;
	int i;

	EXPECT(ia32_supported(), 0);
	EXPECT(PROGRAM(ia32), 0);
	EXPECT(S1(SYS_pipe, fds), 0);
	pid = rt_fork();
	CHECK(pid >= 0);
	if (pid == 0)
	{
		S2(SYS_dup2, fds[0], 0);
		S1(SYS_close, fds[0]);
		S1(SYS_close, fds[1]);
		S3(SYS_execve, "ia32", argv, 0);
		rt_exit(126);
	}
	for (i = 0; i < 3; i++)
	{
		rt_sleep_ms(50);
		EXPECT(S2(SYS_kill, pid, SIGSTOP), 0);
		rt_sleep_ms(20);
		EXPECT(S2(SYS_kill, pid, SIGCONT), 0);
	}
	rt_sleep_ms(20);
	EXPECT(S4(SYS_wait4, pid, &status, 1, 0), 0);
	EXPECT(S3(SYS_write, fds[1], "x", 1), 1);
	EXPECT(conf_child_status(pid, &status, WAIT_MS), pid);
	EXPECT(status, 0);
	S1(SYS_close, fds[0]);
	S1(SYS_close, fds[1]);
	S1(SYS_unlink, "ia32");
	return CONF_PASS;
}

#else

#define X86_ONLY(name)                                                       \
	int name(void)                                                       \
	{                                                                    \
		return CONF_TCONF;                                           \
	}

X86_ONLY(x86_exec_registers)
X86_ONLY(x86_ia32_static)
X86_ONLY(x86_ia32_start)
X86_ONLY(x86_ia32_address_limit)
X86_ONLY(x86_ia32_children)
X86_ONLY(x86_ia32_interpreter)
X86_ONLY(x86_ia32_bad_elf)
X86_ONLY(x86_int80_from_64bit)
X86_ONLY(x86_ia32_ptrace)
X86_ONLY(x86_ia32_restart)
X86_ONLY(x86_ptrace_call_number)
X86_ONLY(x86_sigreturn_restarts_nothing)
X86_ONLY(x86_ia32_sigaction)
X86_ONLY(x86_ia32_signal_frames)
X86_ONLY(x86_ia32_signal_edit)
X86_ONLY(x86_ia32_siginfo)
X86_ONLY(x86_ia32_sigaltstack)
X86_ONLY(x86_ia32_signal_hostile)
X86_ONLY(x86_ia32_handler_of_64bit)
X86_ONLY(x86_ia32_debugger)
X86_ONLY(x86_ia32_tracer)
X86_ONLY(x86_ia32_auxv)
X86_ONLY(x86_ia32_regset)
X86_ONLY(x86_ia32_core_dump)
X86_ONLY(x86_ia32_misc_task)
X86_ONLY(x86_ia32_misc_files)
X86_ONLY(x86_ia32_misc_ldt)
X86_ONLY(x86_ia32_seccomp)
X86_ONLY(x86_int80_seccomp)
X86_ONLY(x86_ia32_sysv_sem)
X86_ONLY(x86_ia32_sysv_msg)
X86_ONLY(x86_ia32_sysv_shm)
X86_ONLY(x86_ia32_statfs)
X86_ONLY(x86_ia32_locks)
X86_ONLY(x86_ia32_limits)
X86_ONLY(x86_ia32_sock_msg)
X86_ONLY(x86_ia32_sock_control)
X86_ONLY(x86_ia32_sock_mmsg)
X86_ONLY(x86_ia32_sockopt)
X86_ONLY(x86_ia32_socketcall)
X86_ONLY(x86_ia32_ifreq)
X86_ONLY(x86_ia32_clocks)
X86_ONLY(x86_ia32_sleep)
X86_ONLY(x86_ia32_timers)
X86_ONLY(x86_ia32_select_poll)
X86_ONLY(x86_ia32_usage)
X86_ONLY(x86_ia32_utimes)
X86_ONLY(x86_ia32_ipc_times)
X86_ONLY(x86_ia32_threads)
X86_ONLY(x86_ia32_clone_bad_tls)
X86_ONLY(x86_ia32_futex)
X86_ONLY(x86_ia32_robust_list)

#endif
