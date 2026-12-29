/* SPDX-License-Identifier: GPL-3.0-only */
/*
 * A static i386 program without a C library, for cases_x86_ia32.c: argv[1]
 * says which part to run. It exits with 0, or prints the line of the first
 * check that fails and exits with 1. Structures and numbers are those of the
 * Linux headers for i386.
 */

#include <stdint.h>
#include <asm/stat.h>
#include <asm/unistd_32.h>
#include <linux/auxvec.h>
#include <linux/elf.h>

#define TASK_SIZE	0xffffe000U
#define PAGE		4096U

#define USER32_CS	0x23
#define USER_CS		0x33
#define USER_DS		0x2b

#define EBADF_		9
#define ENOMEM_		12
#define EFAULT_		14
#define EINVAL_		22
#define ENOTTY_		25
#define ENOSYS_		38

#define PROT_RW		3
#define MAP_PRIVATE_	0x02
#define MAP_FIXED_	0x10
#define MAP_ANON_	0x20
#define O_RDWR_CREAT_TRUNC (02 | 0100 | 01000)

#define SYS64_MMAP	9
#define SYS64_MUNMAP	11
#define SYS64_MREMAP	25
#define SYS64_GETPID	39

#define NARGS(a)	((long)(a))
#define SC(nr, a, b, c, d, e, f)                                             \
	sys(nr, NARGS(a), NARGS(b), NARGS(c), NARGS(d), NARGS(e), NARGS(f))
#define SC3(nr, a, b, c) SC(nr, a, b, c, 0, 0, 0)
#define CHECK(cond)                                                          \
	do                                                                   \
	{                                                                    \
		if (!(cond))                                                 \
			fail(__LINE__);                                      \
	} while (0)

struct iovec32
{
	const void *base;
	uint32_t len;
};

/* What _start found, before any code of the compiler ran. */
uint32_t start_regs[8];		/* PUSHA order: edi esi ebp esp ebx edx ecx eax */
uint16_t start_segs[6];		/* cs ss ds es fs gs */
uint32_t start_flags;
uint64_t start_high[8];		/* r8 to r15 */

/* The arguments and the result of a system call of the 64-bit ABI. */
uint64_t call64[7];
uint64_t call64_ret;

__asm__(".text\n"
	".globl _start\n"
	"_start:\n"
	"	mov %edi, start_regs\n"
	"	mov %esi, start_regs+4\n"
	"	mov %ebp, start_regs+8\n"
	"	mov %esp, start_regs+12\n"
	"	mov %ebx, start_regs+16\n"
	"	mov %edx, start_regs+20\n"
	"	mov %ecx, start_regs+24\n"
	"	mov %eax, start_regs+28\n"
	"	mov %cs, start_segs\n"
	"	mov %ss, start_segs+2\n"
	"	mov %ds, start_segs+4\n"
	"	mov %es, start_segs+6\n"
	"	mov %fs, start_segs+8\n"
	"	mov %gs, start_segs+10\n"
	"	mov %esp, %esi\n"
	"	pushf\n"
	"	popl start_flags\n"
	"	lcall $0x33, $high_regs\n"
	"	and $-16, %esp\n"
	"	sub $12, %esp\n"
	"	push %esi\n"
	"	call start_c\n"
	"	hlt\n"
	/* The registers only 64-bit code sees. */
	".code64\n"
	"high_regs:\n"
	"	mov %r8, start_high(%rip)\n"
	"	mov %r9, start_high+8(%rip)\n"
	"	mov %r10, start_high+16(%rip)\n"
	"	mov %r11, start_high+24(%rip)\n"
	"	mov %r12, start_high+32(%rip)\n"
	"	mov %r13, start_high+40(%rip)\n"
	"	mov %r14, start_high+48(%rip)\n"
	"	mov %r15, start_high+56(%rip)\n"
	"	lretl\n"
	/* call64[] by SYSCALL, as a 64-bit program does it. */
	"do_call64:\n"
	"	mov call64(%rip), %rax\n"
	"	mov call64+8(%rip), %rdi\n"
	"	mov call64+16(%rip), %rsi\n"
	"	mov call64+24(%rip), %rdx\n"
	"	mov call64+32(%rip), %r10\n"
	"	mov call64+40(%rip), %r8\n"
	"	mov call64+48(%rip), %r9\n"
	"	syscall\n"
	"	mov %rax, call64_ret(%rip)\n"
	"	lretl\n"
	".code32\n");

static long sys(long nr, long a, long b, long c, long d, long e, long f)
{
	long args[7] = { nr, b, c, d, e, f, a };
	long ret;

	/* EBX and EBP by hand: the compiler may need them. */
	__asm__ volatile("push %%ebx\n"
			 "push %%ebp\n"
			 "mov 24(%%eax), %%ebx\n"
			 "mov 4(%%eax), %%ecx\n"
			 "mov 8(%%eax), %%edx\n"
			 "mov 12(%%eax), %%esi\n"
			 "mov 16(%%eax), %%edi\n"
			 "mov 20(%%eax), %%ebp\n"
			 "mov (%%eax), %%eax\n"
			 "int $0x80\n"
			 "pop %%ebp\n"
			 "pop %%ebx\n"
			 : "=a"(ret)
			 : "0"(args)
			 : "ecx", "edx", "esi", "edi", "memory", "cc");
	return ret;
}

static int64_t sys64(uint64_t nr, uint64_t a, uint64_t b, uint64_t c,
		     uint64_t d, uint64_t e, uint64_t f)
{
	call64[0] = nr;
	call64[1] = a;
	call64[2] = b;
	call64[3] = c;
	call64[4] = d;
	call64[5] = e;
	call64[6] = f;
	__asm__ volatile("lcall $0x33, $do_call64"
			 : : : "eax", "ecx", "edx", "esi", "edi", "memory",
			   "cc");
	return (int64_t)call64_ret;
}

static __attribute__((noreturn)) void quit(int code)
{
	for (;;)
		SC3(__NR_exit_group, code, 0, 0);
}

static uint32_t length(const char *s)
{
	uint32_t n = 0;

	while (s[n])
		n++;
	return n;
}

static int same(const char *a, const char *b)
{
	while (*a && *a == *b)
	{
		a++;
		b++;
	}
	return *a == *b;
}

static __attribute__((noreturn)) void fail(int line)
{
	char text[] = "# x86/ia32.c:0000\n";
	int i;

	for (i = 16; i > 12; i--, line /= 10)
		text[i] = (char)('0' + line % 10);
	SC3(__NR_write, 1, text, sizeof(text) - 1);
	quit(1);
}

/* argc, argv, envp and auxv, in words of 4 bytes. */
static void check_stack(uint32_t *sp)
{
	uint32_t *aux = sp + 1 + sp[0] + 1;
	uint32_t seen = 0;

	CHECK(sp[0] == 3);
	CHECK(same((char *)sp[2], "basic") && same((char *)sp[3], "arg"));
	CHECK(sp[4] == 0);
	CHECK(same((char *)aux[0], "NAME=value") && aux[1] == 0);
	for (aux += 2; aux[0] != AT_NULL; aux += 2)
	{
		if (aux[0] < 32)
			seen |= 1U << aux[0];
		if (aux[0] == AT_PHENT)
			CHECK(aux[1] == sizeof(Elf32_Phdr));
		if (aux[0] == AT_PAGESZ)
			CHECK(aux[1] == PAGE);
		if (aux[0] == AT_PHDR)
			CHECK(((Elf32_Phdr *)aux[1])->p_type != 0);
		if (aux[0] == AT_PLATFORM)
			CHECK(same((char *)aux[1], "i686"));
		if (aux[0] == AT_EXECFN)
			CHECK(same((char *)aux[1], "ia32"));
		/* A vDSO, if any, is one this program can call. */
		if (aux[0] == AT_SYSINFO_EHDR && aux[1] != 0)
			CHECK(((Elf32_Ehdr *)aux[1])->e_machine == EM_386);
	}
	CHECK(seen & (1U << AT_PHDR) && seen & (1U << AT_ENTRY) &&
	      seen & (1U << AT_RANDOM) && seen & (1U << AT_PLATFORM));
}

static void check_files(void)
{
	struct iovec32 iov[2] = { { "hello ", 6 }, { "world", 5 } };
	struct stat64 st;
	struct stat64 by_name;
	char buf[16];
	int64_t pos = -1;
	long fd = SC3(__NR_open, "ia32-file", O_RDWR_CREAT_TRUNC, 0640);

	CHECK(fd >= 0);
	CHECK(SC3(__NR_writev, fd, iov, 2) == 11);
	CHECK(SC3(__NR_lseek, fd, -5, 2) == 6);
	CHECK(SC3(__NR_read, fd, buf, sizeof(buf)) == 5);
	CHECK(buf[0] == 'w' && buf[4] == 'd');
	CHECK(SC(__NR_pread64, fd, buf, 4, 1, 0, 0) == 4 && buf[0] == 'e');
	/* A size of over 4 GiB crosses in two registers, and in two words. */
	CHECK(SC(__NR_ftruncate64, fd, 0x1000, 1, 0, 0, 0) == 0);
	CHECK(SC(__NR__llseek, fd, 0, 0, &pos, 2, 0) == 0);
	CHECK(pos == 0x100001000LL);
	((char *)&st)[sizeof(st) - 1] = 0x55;
	CHECK(SC3(__NR_fstat64, fd, &st, 0) == 0);
	CHECK(st.st_size == 0x100001000LL && (st.st_mode & 0777) == 0640);
	CHECK(st.st_nlink == 1 && st.st_blksize != 0 && st.st_mtime != 0);
	CHECK((unsigned long)st.st_ino == st.__st_ino);
	CHECK(SC3(__NR_stat64, "ia32-file", &by_name, 0) == 0);
	CHECK(by_name.st_ino == st.st_ino && by_name.st_dev == st.st_dev);
	CHECK(SC3(__NR_ftruncate64, fd, 0, 0) == 0);
	CHECK(SC3(__NR_close, fd, 0, 0) == 0);
	CHECK(SC3(__NR_unlink, "ia32-file", 0, 0) == 0);
	CHECK(SC3(__NR_close, fd, 0, 0) == -EBADF_);
}

static void check_memory(void)
{
	uint32_t brk = (uint32_t)SC3(__NR_brk, 0, 0, 0);
	uint32_t *map;

	CHECK(brk != 0 && brk < TASK_SIZE);
	CHECK((uint32_t)SC3(__NR_brk, brk + 3 * PAGE, 0, 0) == brk + 3 * PAGE);
	*(uint32_t *)(brk + 2 * PAGE) = 7;
	map = (uint32_t *)SC(__NR_mmap2, 0, 16 * PAGE, PROT_RW,
			     MAP_PRIVATE_ | MAP_ANON_, -1, 0);
	CHECK((uint32_t)map < TASK_SIZE - 16 * PAGE);
	map[0] = 1;
	map[16 * PAGE / 4 - 1] = 2;
	CHECK(SC3(__NR_munmap, map, 16 * PAGE, 0) == 0);
}

static void run_basic(uint32_t *sp)
{
	check_stack(sp);
	check_files();
	check_memory();
	/* No call, and one IR0 has no conversion for. */
	CHECK(SC3(9999, 0, 0, 0) == -ENOSYS_);
	CHECK(SC3(-1, 0, 0, 0) == -ENOSYS_);
	CHECK(SC3(__NR_ioctl, 0, 0x12345678, 0) == -ENOTTY_);
}

/* The state a program starts in: nothing of the kernel's, nor of the last. */
static void run_start(void)
{
	int i;

	for (i = 0; i < 8; i++)
	{
		CHECK(i == 3 || start_regs[i] == 0);
		CHECK(start_high[i] == 0);
	}
	CHECK(start_regs[3] % 16 == 0 && start_regs[3] < TASK_SIZE);
	CHECK(start_segs[0] == USER32_CS && start_segs[1] == USER_DS);
	CHECK(start_segs[2] == USER_DS && start_segs[3] == USER_DS);
	CHECK(start_segs[4] == 0 && start_segs[5] == 0);
	/* IF, and neither IOPL, NT, TF nor AC. */
	CHECK((start_flags & 0x47300) == 0x200);
}

/* Nothing is mapped past the end of a 32-bit address space, by either ABI. */
static void run_limit(void)
{
	const uint32_t flags = MAP_PRIVATE_ | MAP_ANON_;
	struct iovec32 iov = { (void *)0xfffffff0U, 0x100 };
	uint32_t map;
	int64_t r;

	CHECK(SC(__NR_mmap2, TASK_SIZE, PAGE, PROT_RW, flags | MAP_FIXED_, -1,
		 0) == -ENOMEM_);
	CHECK(SC(__NR_mmap2, TASK_SIZE - PAGE, 2 * PAGE, PROT_RW,
		 flags | MAP_FIXED_, -1, 0) == -ENOMEM_);
	CHECK(SC(__NR_mmap2, 0x10000, 0xfffff000U, PROT_RW, flags, -1, 0) ==
	      -ENOMEM_);
	CHECK(SC3(__NR_munmap, TASK_SIZE - PAGE, 2 * PAGE, 0) == -EINVAL_);
	CHECK((uint32_t)SC3(__NR_brk, 0xfffff000U, 0, 0) < TASK_SIZE);
	map = (uint32_t)SC(__NR_mmap2, 0, PAGE, PROT_RW, flags, -1, 0);
	CHECK(map < TASK_SIZE);
	CHECK((uint32_t)SC(__NR_mremap, map, PAGE, 0xffff0000U, 1, 0, 0) ==
	      (uint32_t)-ENOMEM_);

	/* 64-bit code in the same program: the limit is the program's. */
	CHECK(sys64(SYS64_GETPID, 0, 0, 0, 0, 0, 0) ==
	      SC3(__NR_getpid, 0, 0, 0));
	r = sys64(SYS64_MMAP, 0x100000000ULL, PAGE, PROT_RW,
		  flags | MAP_FIXED_, (uint64_t)-1, 0);
	CHECK(r == -ENOMEM_);
	r = sys64(SYS64_MMAP, 0x700000000000ULL, PAGE, PROT_RW, flags,
		  (uint64_t)-1, 0);
	CHECK(r == -ENOMEM_ || (r > 0 && r < TASK_SIZE));
	r = sys64(SYS64_MMAP, 0, 0x100000000ULL, PROT_RW, flags, (uint64_t)-1,
		  0);
	CHECK(r == -ENOMEM_);
	r = sys64(SYS64_MREMAP, map, PAGE, PAGE, 3, 0x200000000ULL, 0);
	CHECK(r < 0);
	r = sys64(SYS64_MUNMAP, 0x100000000ULL, PAGE, 0, 0, 0, 0);
	CHECK(r == -EINVAL_);

	/* Buffers at the end, over it, and of a negative length. */
	CHECK(SC3(__NR_write, 1, TASK_SIZE, 1) == -EFAULT_);
	CHECK(SC3(__NR_write, 1, 0xffffffffU, 16) == -EFAULT_);
	CHECK(SC3(__NR_writev, 1, &iov, 1) == -EFAULT_);
	iov.len = 0x80000000U;
	CHECK(SC3(__NR_writev, 1, &iov, 1) == -EINVAL_);
	CHECK(SC3(__NR_writev, 1, 0xfffffffcU, 2) == -EFAULT_);
	CHECK(SC3(__NR_stat64, "/", 0xfffffff0U, 0) == -EFAULT_);
	CHECK(SC3(__NR_execve, "ia32", 0xfffffffcU, 0) == -EFAULT_);
}

static void run_child(void)
{
	char *argv64[] = { "regs64", 0 };
	char *argv32[] = { "ia32", "start", 0 };
	int status = -1;
	int i;

	for (i = 0; i < 2; i++)
	{
		long pid = SC3(__NR_fork, 0, 0, 0);

		CHECK(pid >= 0);
		if (pid == 0)
		{
			SC3(__NR_execve, i ? "ia32" : "regs64",
			    i ? argv32 : argv64, 0);
			quit(126);
		}
		CHECK(SC3(__NR_waitpid, pid, &status, 0) == pid);
		CHECK(status == 0);
	}
}

/* One byte from the parent, over whatever stops the wait for it. */
static void run_read(void)
{
	char c = 0;

	CHECK(SC3(__NR_read, 0, &c, 1) == 1 && c == 'x');
}

static __attribute__((used, noreturn)) void start_c(uint32_t *sp)
{
	const char *what = sp[0] > 1 ? (const char *)sp[2] : "";

	if (same(what, "basic"))
		run_basic(sp);
	else if (same(what, "start"))
		run_start();
	else if (same(what, "limit"))
		run_limit();
	else if (same(what, "child"))
		run_child();
	else if (same(what, "read"))
		run_read();
	else
		fail(__LINE__);
	SC3(__NR_write, 1, "# ia32 ok\n", length("# ia32 ok\n"));
	quit(0);
}
