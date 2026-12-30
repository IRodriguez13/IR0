/**
 * IR0 Kernel — Core system software
 * Copyright (C) 2026  Iván Rodriguez
 *
 * File: cases_mm.c
 * Description: Conformance cases for mmap/munmap/mprotect/brk/madvise and
 *              the time syscalls. Expected results follow Linux (mm/mmap.c,
 *              mm/mprotect.c, mm/madvise.c, kernel/time/) and the
 *              man-pages ERRORS sections.
 */

/* SPDX-License-Identifier: GPL-3.0-only */

#include "conf.h"

#include <sys/ipc.h>
#include <sys/mman.h>
#include <sys/shm.h>
#include <sys/stat.h>
#include <sys/statfs.h>
#include <sys/sysinfo.h>
#include <sys/time.h>
#include <time.h>

#define WAIT_MS 5000L
/* mm_swap_pressure: its blank disk, the RAM it asks past what is free. */
#define PRESSURE_DISK_MIN (96L << 20)
#define PRESSURE_EXTRA (32L << 20)
#define PRESSURE_WORKERS 2
#define PRESSURE_WAIT_MS 300000L
/* How long a worker waits for the others to write; then one of them died. */
#define PRESSURE_BARRIER_MS 60000L
/* mm_overload_kills_and_answers: its tasks, and how long it waits for them. */
#define OVERLOAD_HOGS 4
#define OVERLOAD_FORKERS 4
#define OVERLOAD_PROBE_PAGES 16
#define OVERLOAD_KILL_MS 30000L
/* Swap for the forks: enough to be full, little to write on a slow disk. */
#define OVERLOAD_FORK_SWAP (24L << 20)
/* One kill gives the forks little time to be refused: see two. */
#define OVERLOAD_FORK_KILLS 2
#define OVERLOAD_ANSWER_MS 5000L
/* mm_swapoff_after_kill: tasks, the pages of each in swap, and times. */
#define KILLED_TASKS 8
#define KILLED_PAGES 512
#define KILLED_ROUNDS 20
/* mm_swapoff_signal: pages to bring back, and when the signal comes. */
#define SIGNALLED_PAGES 8192
#define SIGNALLED_US 2000
#define PR_SET_NAME 15
#define PG RT_PAGE
#define SWAP_PAGES 64
/* getauxval(AT_MINSIGSTKSZ), and the Linux MINSIGSTKSZ floor. */
#define AT_MINSIGSTKSZ 51
#if defined(__x86_64__)
#define CONF_MINSIGSTKSZ 2048UL
#else
#define CONF_MINSIGSTKSZ 5120UL
#endif

static long map_anon(long pages, int prot)
{
	return S6(SYS_mmap, 0, pages * PG, prot, MAP_PRIVATE | MAP_ANONYMOUS, -1,
		  0);
}

/* Run touch(addr, write) in a child; return its termination signal. */
static long child_touch(volatile char *addr, int write)
{
	int status = 0;
	long pid = rt_fork();
	long ret;

	if (pid < 0)
		return pid;
	if (pid == 0)
	{
		if (write)
			*addr = 1;
		else
			(void)*addr;
		rt_exit(0);
	}
	ret = conf_child_status(pid, &status, WAIT_MS);
	if (ret != pid)
		return ret;
	return RT_SIGNALED(status) ? RT_TERMSIG(status) : 0;
}

int mm_mmap_anon_zeroed(void)
{
	volatile unsigned char *p;
	long a;
	unsigned long i;

	OK(a, map_anon(4, PROT_READ | PROT_WRITE));
	CHECK((a & (PG - 1)) == 0);
	p = (volatile unsigned char *)a;
	for (i = 0; i < 4 * PG; i += 512)
		CHECK(p[i] == 0);
	p[0] = 0xaa;
	p[4 * PG - 1] = 0x55;
	CHECK(p[0] == 0xaa && p[4 * PG - 1] == 0x55);
	EXPECT(S2(SYS_munmap, a, 4 * PG), 0);
	return CONF_PASS;
}

int mm_mmap_einval(void)
{
	long a;

	EXPECT_ERR(S6(SYS_mmap, 0, 0, PROT_READ, MAP_PRIVATE | MAP_ANONYMOUS, -1,
		      0), EINVAL);
	EXPECT_ERR(S6(SYS_mmap, 0, PG, PROT_READ, MAP_ANONYMOUS, -1, 0), EINVAL);
	OK(a, map_anon(1, PROT_READ));
	EXPECT_ERR(S6(SYS_mmap, a + 1, PG, PROT_READ,
		      MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED, -1, 0), EINVAL);
	EXPECT_ERR(S6(SYS_mmap, 0, PG, PROT_READ, MAP_PRIVATE, -1, 0), EBADF);
	EXPECT_ERR(S6(SYS_mmap, 0, PG, PROT_READ, MAP_PRIVATE, 4000, 0), EBADF);
	EXPECT_ERR(S2(SYS_munmap, a + 1, PG), EINVAL);
	EXPECT_ERR(S2(SYS_munmap, a, 0), EINVAL);
	return CONF_PASS;
}

/* mremap(2): errors of Linux mm/mremap.c, then shrink and grow in place. */
int mm_mremap_errors_inplace(void)
{
	long a;
	long b;

	OK(a, map_anon(4, PROT_READ | PROT_WRITE));
	EXPECT_ERR(S5(SYS_mremap, a + 1, PG, 2 * PG, MREMAP_MAYMOVE, 0), EINVAL);
	EXPECT_ERR(S5(SYS_mremap, a, PG, 2 * PG, 8, 0), EINVAL);
	EXPECT_ERR(S5(SYS_mremap, a, PG, 0, MREMAP_MAYMOVE, 0), EINVAL);
	EXPECT_ERR(S5(SYS_mremap, a, PG, 2 * PG, MREMAP_FIXED, a + 8 * PG),
		   EINVAL);
	/* The old range must lie inside one mapping. */
	OK(b, S2(SYS_munmap, a + 3 * PG, PG));
	EXPECT_ERR(S5(SYS_mremap, a + 3 * PG, PG, 2 * PG, MREMAP_MAYMOVE, 0),
		   EFAULT);
	EXPECT_ERR(S5(SYS_mremap, a, 4 * PG, 8 * PG, MREMAP_MAYMOVE, 0), EFAULT);
	((volatile char *)a)[0] = 'x';
	/* Shrink: the tail goes, the head stays where it was. */
	EXPECT(S5(SYS_mremap, a, 3 * PG, PG, 0, 0), a);
	OK(b, S6(SYS_mmap, a + PG, PG, PROT_READ,
		 MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED_NOREPLACE, -1, 0));
	CHECK(b == a + (long)PG);
	/* Growing over a mapping does not happen without MREMAP_MAYMOVE. */
	EXPECT_ERR(S5(SYS_mremap, a, PG, 2 * PG, 0, 0), ENOMEM);
	OK(b, S2(SYS_munmap, a + PG, PG));
	/* With room after it, it grows in place and keeps its data. */
	EXPECT(S5(SYS_mremap, a, PG, 3 * PG, 0, 0), a);
	CHECK(((volatile char *)a)[0] == 'x');
	((volatile char *)a)[2 * PG] = 'y';
	CHECK(((volatile char *)a)[PG] == 0);
	OK(b, S2(SYS_munmap, a, 3 * PG));
	return CONF_PASS;
}

/* mremap(2) moving: the pages go along, the old range is gone. */
int mm_mremap_move(void)
{
	volatile char *p;
	long a;
	long b;
	long c;
	long i;

	/* A reserve of ours: its third page keeps a from growing in place. */
	OK(a, map_anon(3, PROT_NONE));
	OK(b, map_anon(2, PROT_NONE));
	OK(c, S6(SYS_mmap, a, 2 * PG, PROT_READ | PROT_WRITE,
		 MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED, -1, 0));
	p = (volatile char *)a;
	for (i = 0; i < 2 * (long)PG; i += 512)
		p[i] = (char)(i / 512 + 1);
	OK(c, S5(SYS_mremap, a, 2 * PG, 64 * PG, MREMAP_MAYMOVE, 0));
	CHECK(c != a);
	p = (volatile char *)c;
	for (i = 0; i < 2 * (long)PG; i += 512)
		CHECK(p[i] == (char)(i / 512 + 1));
	CHECK(p[63 * PG] == 0);
	p[63 * PG] = 'z';
	/* The old address is free again. */
	EXPECT(S6(SYS_mmap, a, PG, PROT_READ,
		  MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED_NOREPLACE, -1, 0), a);
	/* MREMAP_FIXED puts it where asked, replacing what is there. */
	EXPECT(S5(SYS_mremap, c, 64 * PG, 2 * PG, MREMAP_MAYMOVE | MREMAP_FIXED,
		  b), b);
	p = (volatile char *)b;
	CHECK(p[0] == 1 && p[PG + 512] == (char)(PG / 512 + 2));
	/* MREMAP_DONTUNMAP leaves the old range mapped and empty. */
	OK(c, S5(SYS_mremap, b, 2 * PG, 2 * PG,
		 MREMAP_MAYMOVE | MREMAP_DONTUNMAP, 0));
	CHECK(c != b && ((volatile char *)c)[0] == 1);
	CHECK(((volatile char *)b)[0] == 0);
	OK(i, S2(SYS_munmap, b, 2 * PG));
	OK(i, S2(SYS_munmap, c, 2 * PG));
	OK(i, S2(SYS_munmap, a, 3 * PG));
	return CONF_PASS;
}

/* mremap(2) of shared memory and of a file: both see the same pages. */
int mm_mremap_shared_file(void)
{
	char buf[8];
	volatile char *p;
	long fd;
	long a;
	long b;
	long c;

	/* In a reserve of ours whose second page keeps it from growing. */
	OK(a, map_anon(2, PROT_NONE));
	OK(c, S6(SYS_mmap, a, PG, PROT_READ | PROT_WRITE,
		 MAP_SHARED | MAP_ANONYMOUS | MAP_FIXED, -1, 0));
	((volatile char *)a)[10] = 's';
	OK(b, S5(SYS_mremap, a, PG, 4 * PG, MREMAP_MAYMOVE, 0));
	/* Past the object's size is SIGBUS on Linux: only its page is read. */
	CHECK(((volatile char *)b)[10] == 's');
	OK(c, S2(SYS_munmap, b, 4 * PG));
	OK(c, S2(SYS_munmap, a + PG, PG));

	OK(fd, conf_creat("mremap", "0123456789"));
	OK(c, S2(SYS_ftruncate, fd, 2 * PG));
	OK(a, map_anon(2, PROT_NONE));
	OK(c, S6(SYS_mmap, a, PG, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_FIXED,
		 fd, 0));
	OK(b, S5(SYS_mremap, a, PG, 2 * PG, MREMAP_MAYMOVE, 0));
	p = (volatile char *)b;
	CHECK(p[0] == '0' && p[9] == '9' && p[PG] == 0);
	p[PG + 1] = 'w';
	OK(c, S4(SYS_pread64, fd, (long)buf, 2, PG));
	CHECK(c == 2 && buf[1] == 'w');
	OK(c, S2(SYS_munmap, b, 2 * PG));
	OK(c, S2(SYS_munmap, a + PG, PG));
	OK(c, S1(SYS_close, fd));
	return CONF_PASS;
}

/*
 * A 64-bit process has the whole lower half (Linux TASK_SIZE): an 8 GiB
 * reservation without access, the way a JVM sets its heap aside, and a
 * stack above 4 GiB.
 */
int mm_user_va_wide(void)
{
	volatile int local = 0;
	long a;
	long r;

	OK(a, S6(SYS_mmap, 0, 1UL << 33, PROT_NONE,
		 MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0));
	CHECK((unsigned long)a >= 1UL << 32);
	OK(r, S3(SYS_mprotect, a + (1L << 32), PG, PROT_READ | PROT_WRITE));
	((volatile char *)a)[1L << 32] = 'm';
	CHECK(((volatile char *)a)[(1L << 32) + 1] == 0);
	OK(r, S2(SYS_munmap, a, 1UL << 33));
	CHECK((unsigned long)&local > 1UL << 32);
	(void)local;
	return CONF_PASS;
}

/* Use @bytes of stack, a page at a time from the top: 0 if it held. */
static __attribute__((noinline)) int stack_use(long bytes)
{
	volatile char big[6L << 20];
	long i;

	for (i = (long)sizeof(big) - 1; i >= 0 && i >= (long)sizeof(big) - bytes;
	     i -= 4096)
		big[i] = (char)i;
	return big[sizeof(big) - 1] == (char)(sizeof(big) - 1) ? 0 : 1;
}

/* The main stack takes 6 MiB under the default 8 MiB RLIMIT_STACK. */
int mm_main_stack_8m(void)
{
	int status = 0;
	long pid = rt_fork();

	if (pid == 0)
		rt_exit(stack_use(6L << 20));
	CHECK(pid > 0);
	EXPECT(conf_child_status(pid, &status, WAIT_MS), pid);
	CHECK(status == 0);
	return CONF_PASS;
}

int mm_mmap_huge_enomem(void)
{
	/* 1 TiB of private anonymous memory exceeds any guest commit limit. */
	EXPECT_ERR(S6(SYS_mmap, 0, 1UL << 40, PROT_READ | PROT_WRITE,
		      MAP_PRIVATE | MAP_ANONYMOUS, -1, 0), ENOMEM);
	return CONF_PASS;
}

int mm_munmap_then_segv(void)
{
	long a;

	OK(a, map_anon(1, PROT_READ | PROT_WRITE));
	*(volatile char *)a = 1;
	EXPECT(S2(SYS_munmap, a, PG), 0);
	EXPECT(child_touch((volatile char *)a, 0), SIGSEGV);
	/* Unmapping a hole again is not an error. */
	EXPECT(S2(SYS_munmap, a, PG), 0);
	return CONF_PASS;
}

int mm_munmap_middle(void)
{
	volatile char *p;
	long a;

	OK(a, map_anon(3, PROT_READ | PROT_WRITE));
	p = (volatile char *)a;
	p[0] = 1;
	p[PG] = 2;
	p[2 * PG] = 3;
	EXPECT(S2(SYS_munmap, a + PG, PG), 0);
	CHECK(p[0] == 1 && p[2 * PG] == 3);
	EXPECT(child_touch(p + PG, 0), SIGSEGV);
	return CONF_PASS;
}

int mm_mprotect_readonly(void)
{
	volatile char *p;
	long a;

	OK(a, map_anon(1, PROT_READ | PROT_WRITE));
	p = (volatile char *)a;
	p[0] = 7;
	EXPECT(S3(SYS_mprotect, a, PG, PROT_READ), 0);
	CHECK(p[0] == 7);
	EXPECT(child_touch(p, 1), SIGSEGV);
	EXPECT(S3(SYS_mprotect, a, PG, PROT_NONE), 0);
	EXPECT(child_touch(p, 0), SIGSEGV);
	EXPECT(S3(SYS_mprotect, a, PG, PROT_READ | PROT_WRITE), 0);
	p[0] = 8;
	CHECK(p[0] == 8);
	return CONF_PASS;
}

int mm_mprotect_errors(void)
{
	long a;

	OK(a, map_anon(1, PROT_READ | PROT_WRITE));
	EXPECT_ERR(S3(SYS_mprotect, a + 1, PG, PROT_READ), EINVAL);
	EXPECT_ERR(S3(SYS_mprotect, a, PG, 0x7f000000), EINVAL);
	/* An empty range succeeds; page 0 is aligned, so it is ENOMEM (mprotect01). */
	EXPECT(S3(SYS_mprotect, a, 0, PROT_READ), 0);
	EXPECT_ERR(S3(SYS_mprotect, 0, PG + 1, PROT_READ), ENOMEM);
	EXPECT(S2(SYS_munmap, a, PG), 0);
	EXPECT_ERR(S3(SYS_mprotect, a, PG, PROT_READ), ENOMEM);
	return CONF_PASS;
}

/*
 * One mprotect(2) may span several VMAs: they split and merge again as the
 * protections change (LTP mprotect05, Linux 2fcd07b7ccd5). A hole in the
 * range is ENOMEM; PROT_WRITE on a shared map of a read-only file is EACCES.
 */
int mm_mprotect_split_merge(void)
{
	volatile char *p;
	long fd;
	long a;

	OK(fd, conf_creat("f", 0));
	OK(a, S6(SYS_mmap, 0, 5 * PG, PROT_READ, MAP_SHARED, fd, 0));
	EXPECT(S3(SYS_mprotect, a + PG, PG, PROT_EXEC), 0);
	EXPECT(S3(SYS_mprotect, a + 3 * PG, PG, PROT_WRITE), 0);
	EXPECT(S3(SYS_mprotect, a + PG, 4 * PG, PROT_READ), 0);
	EXPECT(S2(SYS_munmap, a, 5 * PG), 0);

	OK(a, map_anon(4, PROT_READ | PROT_WRITE));
	p = (volatile char *)a;
	EXPECT(S3(SYS_mprotect, a + PG, PG, PROT_READ), 0);
	EXPECT(child_touch(p + PG, 1), SIGSEGV);
	EXPECT(S3(SYS_mprotect, a, 4 * PG, PROT_READ | PROT_WRITE), 0);
	p[PG] = 1;
	CHECK(p[PG] == 1);
	EXPECT(S2(SYS_munmap, a + 2 * PG, PG), 0);
	EXPECT_ERR(S3(SYS_mprotect, a, 4 * PG, PROT_READ), ENOMEM);
	EXPECT(S2(SYS_munmap, a, 4 * PG), 0);

	EXPECT(S1(SYS_close, fd), 0);
	OK(fd, S4(SYS_openat, AT_FDCWD, "f", O_RDONLY, 0));
	OK(a, S6(SYS_mmap, 0, PG, PROT_READ, MAP_SHARED, fd, 0));
	EXPECT_ERR(S3(SYS_mprotect, a, PG, PROT_READ | PROT_WRITE), EACCES);
	EXPECT(S3(SYS_mprotect, a, PG, PROT_READ), 0);
	EXPECT(S2(SYS_munmap, a, PG), 0);
	EXPECT(S1(SYS_close, fd), 0);
	return CONF_PASS;
}

/* A leaf function with no PC-relative reference: its bytes run anywhere. */
static __attribute__((noinline, aligned(64))) int exec_copy_probe(void)
{
	return 42;
}

/*
 * Code copied into a writable page runs once mprotect(2) makes the page
 * executable after the libgcc cache flush (LTP mprotect04). On arm64 that
 * flush reads CTR_EL0 and cleans the caches from EL0, which Linux allows
 * (SCTLR_EL1.UCT and UCI).
 */
int mm_mprotect_exec_copy(void)
{
	int status = 0;
	long pid;
	long a;

	OK(a, map_anon(1, PROT_READ | PROT_WRITE));
	pid = rt_fork();
	if (pid == 0)
	{
		volatile unsigned char *dst = (volatile unsigned char *)a;
		const volatile unsigned char *src =
			(const volatile unsigned char *)(uintptr_t)exec_copy_probe;
		int (*fn)(void) = (int (*)(void))a;
		int i;

		for (i = 0; i < 64; i++)
			dst[i] = src[i];
		__builtin___clear_cache((char *)a, (char *)a + 64);
		if (S3(SYS_mprotect, a, PG, PROT_READ | PROT_EXEC) != 0)
			rt_exit(2);
		rt_exit(fn() == 42 ? 0 : 1);
	}
	CHECK(pid > 0);
	EXPECT(conf_child_status(pid, &status, WAIT_MS), pid);
	if (RT_SIGNALED(status))
		rt_diag("exec copy: child killed by signal", status & 0x7f);
	CHECK(RT_EXITED(status) && ((status >> 8) & 0xff) == 0);
	EXPECT(S2(SYS_munmap, a, PG), 0);
	return CONF_PASS;
}

static volatile int g_lazy_hits;

static void on_lazy_signal(int sig)
{
	(void)sig;
	g_lazy_hits++;
}

/* Linux stack_t: same layout on x86_64 and arm64. */
struct conf_stack
{
	void *sp;
	int flags;
	unsigned long size;
};

/*
 * Map @pages anonymous pages nothing has touched yet: PROT_NONE, then
 * read-write: a thread stack below its guard page.
 */
static long map_lazy(long pages)
{
	long a = map_anon(pages, PROT_NONE);

	if (a < 0)
		return a;
	if (S3(SYS_mprotect, a, pages * PG, PROT_READ | PROT_WRITE) != 0)
		return -EFAULT;
	return a;
}

/*
 * A handler runs on an alternate stack of the smallest size a program
 * gets from sysconf(_SC_MINSIGSTKSZ) (AT_MINSIGSTKSZ, at least
 * MINSIGSTKSZ): the whole frame fits above
 * the stack's base, where a guard page would catch an overflow.
 */
int mm_sigaltstack_min_size(void)
{
	struct conf_stack ss;
	unsigned long min = rt_getauxval(AT_MINSIGSTKSZ);
	int status = 0;
	long pid;
	long a;

	/* glibc sysconf(_SC_MINSIGSTKSZ): never below the constant. */
	if (min < CONF_MINSIGSTKSZ)
		min = CONF_MINSIGSTKSZ;
	rt_diag("minsigstksz=", (long)min);
	CHECK(min < 4 * PG);
	OK(a, map_anon(5, PROT_NONE));
	EXPECT(S3(SYS_mprotect, a + PG, 4 * PG, PROT_READ | PROT_WRITE), 0);
	pid = rt_fork();
	if (pid == 0)
	{
		ss.sp = (void *)(a + PG);
		ss.flags = 0;
		ss.size = min;
		g_lazy_hits = 0;
		if (S2(SYS_sigaltstack, &ss, 0) != 0 ||
		    rt_sigaction(SIGUSR1, on_lazy_signal, SA_ONSTACK, 0) != 0)
			rt_exit(2);
		(void)S2(SYS_kill, S0(SYS_getpid), SIGUSR1);
		rt_exit(g_lazy_hits == 1 ? 0 : 1);
	}
	CHECK(pid > 0);
	EXPECT(conf_child_status(pid, &status, WAIT_MS), pid);
	if (RT_SIGNALED(status))
		rt_diag("child killed by signal ", status & 0x7f);
	CHECK(RT_EXITED(status) && ((status >> 8) & 0xff) == 0);
	EXPECT(S2(SYS_munmap, a, 5 * PG), 0);
	return CONF_PASS;
}

/*
 * The kernel writes to an untouched page of a valid anonymous mapping by
 * faulting it in, as a user store would (Linux uaccess): read(2) fills it
 * and a signal frame lands on it. A thread that never used the low part
 * of its stack gets its handler frame there (nice05: pthread_cancel).
 */
int mm_uaccess_lazy_anon(void)
{
	struct conf_stack ss;
	int status = 0;
	int fds[2];
	long pid;
	long a;

	OK(a, map_lazy(1));
	EXPECT(S2(SYS_pipe2, fds, 0), 0);
	EXPECT(S3(SYS_write, fds[1], "z", 1), 1);
	EXPECT(S3(SYS_read, fds[0], a, 1), 1);
	CHECK(*(volatile char *)a == 'z');
	(void)S1(SYS_close, fds[0]);
	(void)S1(SYS_close, fds[1]);

	OK(a, map_lazy(4));
	pid = rt_fork();
	if (pid == 0)
	{
		ss.sp = (void *)a;
		ss.flags = 0;
		ss.size = 4 * PG;
		if (S2(SYS_sigaltstack, &ss, 0) != 0 ||
		    rt_sigaction(SIGUSR1, on_lazy_signal, SA_ONSTACK, 0) != 0)
			rt_exit(2);
		(void)S2(SYS_kill, S0(SYS_getpid), SIGUSR1);
		rt_exit(g_lazy_hits == 1 ? 0 : 1);
	}
	CHECK(pid > 0);
	EXPECT(conf_child_status(pid, &status, WAIT_MS), pid);
	if (RT_SIGNALED(status))
		rt_diag("lazy sigframe: child killed by signal", status & 0x7f);
	CHECK(RT_EXITED(status) && ((status >> 8) & 0xff) == 0);
	return CONF_PASS;
}

/*
 * What the kernel copies to and from the program, at every alignment around
 * the end of a page: whole, and nothing beside it. The pages were not touched
 * before the first round.
 */
static int copy_edges(long a, const int *fds)
{
	static const int lens[] = { 1, 7, 8, 9, 63, 64, 127, 128, 129, 200 };
	unsigned char out[200];
	unsigned int l;
	int before;
	int i;

	for (i = 0; i < (int)sizeof(out); i++)
		out[i] = (unsigned char)(i * 7 + 1);
	for (l = 0; l < sizeof(lens) / sizeof(lens[0]); l++)
	{
		for (before = 0; before <= 17; before++)
		{
			volatile unsigned char *p =
				(volatile unsigned char *)(a + PG - before);
			const int n = lens[l];

			if (S3(SYS_write, fds[1], out, n) != n ||
			    S3(SYS_read, fds[0], p, n) != n)
				return 1;
			for (i = 0; i < n; i++)
			{
				if (p[i] != out[i])
					return 2;
				p[i] = 0;
			}
			if (p[-1] != 0 || p[n] != 0)
				return 3;
			/* And back, from the same place. */
			for (i = 0; i < n; i++)
				p[i] = out[i];
			if (S3(SYS_write, fds[1], p, n) != n)
				return 4;
			for (i = 0; i < n; i++)
				p[i] = 0;
			if (S3(SYS_read, fds[0], p, n) != n)
				return 5;
			for (i = 0; i < n; i++)
			{
				if (p[i] != out[i])
					return 6;
				p[i] = 0;
			}
		}
	}
	return 0;
}

int mm_uaccess_page_edges(void)
{
	struct stat *st;
	volatile char *p;
	int status = 0;
	int fds[2];
	long pid;
	long a;

	EXPECT(S2(SYS_pipe2, fds, 0), 0);
	OK(a, map_lazy(3));
	EXPECT(copy_edges(a, fds), 0);
	p = (volatile char *)a;

	/* Half of the struct is on a page that may not be written, or is not there. */
	st = (struct stat *)(a + 2 * PG - 16);
	p[2 * PG] = 'k';
	EXPECT(S3(SYS_mprotect, a + 2 * PG, PG, PROT_READ), 0);
	EXPECT_ERR(S4(SYS_newfstatat, AT_FDCWD, ".", st, 0), EFAULT);
	CHECK(p[2 * PG] == 'k');
	EXPECT(S3(SYS_mprotect, a + 2 * PG, PG, PROT_NONE), 0);
	EXPECT_ERR(S4(SYS_newfstatat, AT_FDCWD, ".", st, 0), EFAULT);
	EXPECT_ERR(S3(SYS_write, fds[1], a + 2 * PG, 1), EFAULT);
	EXPECT(S2(SYS_munmap, a + 2 * PG, PG), 0);
	EXPECT_ERR(S4(SYS_newfstatat, AT_FDCWD, ".", st, 0), EFAULT);

	/* Pages shared since fork(2): what a child is given stays its own. */
	p[PG - 1] = 'a';
	p[PG] = 'b';
	pid = rt_fork();
	if (pid == 0)
	{
		if (S3(SYS_write, fds[1], "xy", 2) != 2 ||
		    S3(SYS_read, fds[0], p + PG - 1, 2) != 2)
			rt_exit(1);
		rt_exit(p[PG - 1] == 'x' && p[PG] == 'y' ? 0 : 2);
	}
	CHECK(pid > 0);
	EXPECT(conf_child_status(pid, &status, WAIT_MS), pid);
	EXPECT(status, 0);
	CHECK(p[PG - 1] == 'a' && p[PG] == 'b');
	EXPECT(S2(SYS_munmap, a, 2 * PG), 0);
	(void)S1(SYS_close, fds[0]);
	(void)S1(SYS_close, fds[1]);
	return CONF_PASS;
}

/* Free memory in KiB, by /proc/meminfo; negative if it cannot be read. */
static long mem_free_kb(void)
{
	static const char tag[] = "MemFree:";
	char buf[256];
	long kb = 0;
	long n;
	long fd = S4(SYS_openat, AT_FDCWD, "/proc/meminfo", O_RDONLY, 0);
	int i;
	int j;

	if (fd < 0)
		return fd;
	n = S3(SYS_read, fd, buf, sizeof(buf) - 1);
	(void)S1(SYS_close, fd);
	for (i = 0; i + 8 < n && !rt_memeq(buf + i, tag, 8); i++)
		;
	for (j = i + 8; j < n && buf[j] == ' '; j++)
		;
	for (; j < n && buf[j] >= '0' && buf[j] <= '9'; j++)
		kb = kb * 10 + (buf[j] - '0');
	return kb > 0 ? kb : -EINVAL;
}

/* Pages that a program wrote and then made PROT_NONE go when it ends. */
int mm_protnone_goes_at_exit(void)
{
	const long pages = 1024;
	int status = 0;
	long before;
	long after;
	int round;

	(void)S3(SYS_mkdirat, AT_FDCWD, "/proc", 0555);
	(void)S5(SYS_mount, "proc", "/proc", "proc", 0, 0);
	OK(before, mem_free_kb());
	for (round = 0; round < 8; round++)
	{
		const long pid = rt_fork();

		if (pid == 0)
		{
			const long a = map_anon(pages, PROT_READ | PROT_WRITE);
			long i;

			if (a < 0)
				rt_exit(1);
			for (i = 0; i < pages; i++)
				*(volatile char *)(a + i * PG) = 1;
			rt_exit(S3(SYS_mprotect, a, pages * PG, PROT_NONE) == 0 ? 0 : 2);
		}
		CHECK(pid > 0);
		EXPECT(conf_child_status(pid, &status, WAIT_MS), pid);
		EXPECT(status, 0);
	}
	OK(after, mem_free_kb());
	/* 32 MiB if none went. */
	CHECK(before - after < 16 * 1024);
	return CONF_PASS;
}

int mm_mmap_fixed_replaces(void)
{
	volatile char *p;
	long a;
	long b;

	OK(a, map_anon(2, PROT_READ | PROT_WRITE));
	p = (volatile char *)a;
	p[0] = 9;
	p[PG] = 9;
	OK(b, S6(SYS_mmap, a, PG, PROT_READ | PROT_WRITE,
		 MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED, -1, 0));
	EXPECT(b, a);
	CHECK(p[0] == 0);
	CHECK(p[PG] == 9);
	return CONF_PASS;
}

int mm_mmap_file_private(void)
{
	char buf[8];
	volatile char *p;
	long fd;
	long a;

	OK(fd, conf_creat("f", "filedata"));
	OK(a, S6(SYS_mmap, 0, PG, PROT_READ | PROT_WRITE, MAP_PRIVATE, fd, 0));
	p = (volatile char *)a;
	CHECK(rt_memeq((const void *)a, "filedata", 8));
	CHECK(p[8] == 0 && p[PG - 1] == 0);
	p[0] = 'X';
	EXPECT(S4(SYS_pread64, fd, buf, 8, 0), 8);
	CHECK(buf[0] == 'f');
	EXPECT_ERR(S6(SYS_mmap, 0, PG, PROT_READ, MAP_PRIVATE, fd, 1), EINVAL);
	return CONF_PASS;
}

int mm_mmap_file_shared(void)
{
	char buf[8];
	volatile char *p;
	long fd;
	long a;

	OK(fd, conf_creat("f", "filedata"));
	OK(a, S6(SYS_mmap, 0, PG, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0));
	p = (volatile char *)a;
	p[0] = 'S';
	EXPECT(S3(SYS_msync, a, PG, MS_SYNC), 0);
	EXPECT(S4(SYS_pread64, fd, buf, 8, 0), 8);
	CHECK(buf[0] == 'S');
	return CONF_PASS;
}

/*
 * What is done to a file between two mappings of it, the second one sees:
 * stores of the first, writes, a truncation, and another file of that name.
 */
int mm_mmap_file_again(void)
{
	static char page[PG];
	volatile char *p;
	char c = 0;
	long fd;
	long a;

	rt_fill(page, 'a', sizeof(page));
	OK(fd, conf_creat("f", ""));
	EXPECT(S3(SYS_write, fd, page, PG), PG);
	EXPECT(S3(SYS_write, fd, page, PG), PG);
	OK(a, S6(SYS_mmap, 0, 2 * PG, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0));
	p = (volatile char *)a;
	p[1] = 'S';
	p[PG + 1] = 'T';
	EXPECT(S2(SYS_munmap, a, 2 * PG), 0);
	EXPECT(S4(SYS_pread64, fd, &c, 1, 1), 1);
	CHECK(c == 'S');

	EXPECT(S4(SYS_pwrite64, fd, "w", 1, 2), 1);
	OK(a, S6(SYS_mmap, 0, 2 * PG, PROT_READ, MAP_SHARED, fd, 0));
	p = (volatile char *)a;
	CHECK(p[0] == 'a' && p[1] == 'S' && p[2] == 'w' && p[PG + 1] == 'T');
	EXPECT(S2(SYS_munmap, a, 2 * PG), 0);

	/* Shorter and longer again: zeros, in the page it ended in too. */
	EXPECT(S2(SYS_ftruncate, fd, 2), 0);
	EXPECT(S2(SYS_ftruncate, fd, 3 * PG), 0);
	EXPECT(S4(SYS_pwrite64, fd, "e", 1, 3 * PG), 1);
	OK(a, S6(SYS_mmap, 0, 4 * PG, PROT_READ, MAP_PRIVATE, fd, 0));
	p = (volatile char *)a;
	CHECK(p[0] == 'a' && p[1] == 'S' && p[2] == 0 && p[PG + 1] == 0);
	CHECK(p[2 * PG] == 0 && p[3 * PG] == 'e' && p[3 * PG + 1] == 0);
	EXPECT(S2(SYS_munmap, a, 4 * PG), 0);

	/* The next file may get the same inode number, not these pages. */
	EXPECT(S1(SYS_close, fd), 0);
	EXPECT(S3(SYS_unlinkat, AT_FDCWD, "f", 0), 0);
	OK(fd, conf_creat("f", "new"));
	OK(a, S6(SYS_mmap, 0, PG, PROT_READ, MAP_SHARED, fd, 0));
	p = (volatile char *)a;
	CHECK(p[0] == 'n' && p[2] == 'w' && p[3] == 0);
	EXPECT(S2(SYS_munmap, a, PG), 0);
	EXPECT(S1(SYS_close, fd), 0);
	return CONF_PASS;
}

int mm_mmap_access_mode(void)
{
	long fd;

	OK(fd, conf_creat("f", "x"));
	EXPECT(S1(SYS_close, fd), 0);
	OK(fd, S4(SYS_openat, AT_FDCWD, "f", O_RDONLY, 0));
	EXPECT_ERR(S6(SYS_mmap, 0, PG, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0),
		   EACCES);
	return CONF_PASS;
}

/*
 * mmap(2) of /dev/zero is anonymous memory (Linux mmap_zero()); a shared
 * map of the read-only fd cannot become writable (LTP mprotect01).
 */
int mm_mmap_dev_zero(void)
{
	volatile char *p;
	long fd;
	long a;

	OK(fd, S4(SYS_openat, AT_FDCWD, "/dev/zero", O_RDONLY, 0));
	OK(a, S6(SYS_mmap, 0, PG, PROT_READ, MAP_SHARED, fd, 0));
	CHECK(*(volatile char *)a == 0);
	EXPECT_ERR(S3(SYS_mprotect, a, PG, PROT_WRITE), EACCES);
	EXPECT(S2(SYS_munmap, a, PG), 0);
	EXPECT_ERR(S6(SYS_mmap, 0, PG, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0),
		   EACCES);
	OK(a, S6(SYS_mmap, 0, 2 * PG, PROT_READ | PROT_WRITE, MAP_PRIVATE, fd, 0));
	p = (volatile char *)a;
	CHECK(p[0] == 0 && p[2 * PG - 1] == 0);
	p[PG] = 3;
	CHECK(p[PG] == 3);
	EXPECT(S2(SYS_munmap, a, 2 * PG), 0);
	EXPECT(S1(SYS_close, fd), 0);
	return CONF_PASS;
}

int mm_brk(void)
{
	volatile char *p;
	long cur;
	long next;

	OK(cur, S1(SYS_brk, 0));
	CHECK(cur > 0);
	OK(next, S1(SYS_brk, cur + 4 * PG));
	EXPECT(next, cur + 4 * PG);
	p = (volatile char *)cur;
	p[0] = 1;
	p[4 * PG - 1] = 2;
	CHECK(p[4 * PG - 1] == 2);
	EXPECT(S1(SYS_brk, cur), cur);
	/* An impossible request returns the unchanged break. */
	EXPECT(S1(SYS_brk, RT_KERNEL_ADDR_A), cur);
	return CONF_PASS;
}

int mm_madvise_dontneed(void)
{
	volatile char *p;
	long a;

	OK(a, map_anon(2, PROT_READ | PROT_WRITE));
	p = (volatile char *)a;
	p[0] = 5;
	EXPECT(S3(SYS_madvise, a, 2 * PG, MADV_DONTNEED), 0);
	CHECK(p[0] == 0);
	EXPECT_ERR(S3(SYS_madvise, a + 1, PG, MADV_DONTNEED), EINVAL);
	EXPECT_ERR(S3(SYS_madvise, a, PG, 12345), EINVAL);
	return CONF_PASS;
}

/* Run in a child: 0 when *@p reads @want, 1 otherwise, signal number if killed. */
static long child_reads(volatile char *p, char want)
{
	int status = 0;
	long pid = rt_fork();
	long ret;

	if (pid < 0)
		return pid;
	if (pid == 0)
		rt_exit(*p == want ? 0 : 1);
	ret = conf_child_status(pid, &status, WAIT_MS);
	if (ret != pid)
		return ret;
	return RT_SIGNALED(status) ? RT_TERMSIG(status) : ((status >> 8) & 0xff);
}

/*
 * The madvise(2) advice LTP madvise01 uses (Linux mm/madvise.c): hints
 * succeed, MADV_DONTFORK hides a mapping from the child, MADV_WIPEONFORK
 * gives it zeros, MADV_REMOVE zeros a shared file range, and a hole in
 * the range is ENOMEM.
 */
int mm_madvise_advice(void)
{
	static const int hints[] = { MADV_NORMAL, MADV_RANDOM, MADV_SEQUENTIAL,
				     MADV_WILLNEED, MADV_DONTDUMP, MADV_DODUMP,
				     MADV_COLD, MADV_PAGEOUT };
	char buf[4];
	volatile char *p;
	unsigned int i;
	long fd;
	long a;

	OK(a, map_anon(4, PROT_READ | PROT_WRITE));
	p = (volatile char *)a;
	p[0] = 'a';
	p[PG] = 'b';
	for (i = 0; i < sizeof(hints) / sizeof(hints[0]); i++)
		EXPECT(S3(SYS_madvise, a, 4 * PG, hints[i]), 0);
	CHECK(p[0] == 'a');

	EXPECT(S3(SYS_madvise, a, PG, MADV_DONTFORK), 0);
	EXPECT(child_reads(p, 'a'), SIGSEGV);
	EXPECT(child_reads(p + PG, 'b'), 0);
	EXPECT(S3(SYS_madvise, a, PG, MADV_DOFORK), 0);
	EXPECT(child_reads(p, 'a'), 0);

	EXPECT(S3(SYS_madvise, a + PG, PG, MADV_WIPEONFORK), 0);
	EXPECT(child_reads(p + PG, 0), 0);
	CHECK(p[PG] == 'b');
	EXPECT(S3(SYS_madvise, a + PG, PG, MADV_KEEPONFORK), 0);
	EXPECT(child_reads(p + PG, 'b'), 0);

	EXPECT(S3(SYS_madvise, a, PG, MADV_FREE), 0);
	CHECK(p[0] == 0 || p[0] == 'a');
	EXPECT(S2(SYS_munmap, a + 2 * PG, PG), 0);
	EXPECT_ERR(S3(SYS_madvise, a, 4 * PG, MADV_WILLNEED), ENOMEM);
	EXPECT_ERR(S3(SYS_madvise, a, PG, MADV_REMOVE), EINVAL);

	OK(fd, conf_creat("f", "filedata"));
	OK(a, S6(SYS_mmap, 0, PG, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0));
	EXPECT_ERR(S3(SYS_madvise, a, PG, MADV_WIPEONFORK), EINVAL);
	EXPECT_ERR(S3(SYS_madvise, a, PG, MADV_FREE), EINVAL);
	EXPECT(S3(SYS_madvise, a, PG, MADV_DONTNEED), 0);
	CHECK(rt_memeq((const void *)a, "filedata", 8));
	EXPECT(S3(SYS_madvise, a, PG, MADV_REMOVE), 0);
	CHECK(*(volatile char *)a == 0);
	EXPECT(S4(SYS_pread64, fd, buf, 4, 0), 4);
	CHECK(buf[0] == 0);
	EXPECT(S2(SYS_munmap, a, PG), 0);
	EXPECT(S1(SYS_close, fd), 0);
	return CONF_PASS;
}

#define TMPFS_MAGIC 0x01021994L
#define PAGEOUT_PAGES 16L

/* How many of the PAGEOUT_PAGES pages at @a are in memory, or -errno. */
static long pageout_resident(long a)
{
	unsigned char vec[PAGEOUT_PAGES];
	long n = 0;
	long i;
	long rc = S3(SYS_mincore, a, PAGEOUT_PAGES * PG, vec);

	if (rc != 0)
		return rc;
	for (i = 0; i < PAGEOUT_PAGES; i++)
		n += vec[i] & 1;
	return n;
}

/*
 * Reclaim of the pages of a file that is mapped, asked for with MADV_PAGEOUT:
 * the clean ones leave memory and come back with what they had; what was stored
 * through a shared mapping, and the own pages of a private one, are not lost.
 */
int mm_pageout_file(void)
{
	static char page[4096];
	volatile char *p;
	volatile char *own;
	struct statfs st;
	char buf[2];
	long fd;
	long a;
	long b;
	long i;

	OK(fd, conf_creat("f", ""));
	EXPECT(S2(SYS_fstatfs, fd, &st), 0);
	/* Those pages have nowhere to go without swap. */
	if (st.f_type == TMPFS_MAGIC)
		return CONF_TCONF;
	for (i = 0; i < PAGEOUT_PAGES; i++)
	{
		page[0] = page[PG - 1] = (char)(i + 1);
		EXPECT(S3(SYS_write, fd, page, PG), PG);
	}
	EXPECT(S1(SYS_fsync, fd), 0);
	OK(a, S6(SYS_mmap, 0, PAGEOUT_PAGES * PG, PROT_READ | PROT_WRITE,
		 MAP_SHARED, fd, 0));
	p = (volatile char *)a;
	for (i = 0; i < PAGEOUT_PAGES; i++)
		CHECK(p[i * PG] == (char)(i + 1));
	EXPECT(pageout_resident(a), PAGEOUT_PAGES);
	EXPECT(S3(SYS_madvise, a, PAGEOUT_PAGES * PG, MADV_PAGEOUT), 0);
	CHECK(pageout_resident(a) < PAGEOUT_PAGES);
	for (i = 0; i < PAGEOUT_PAGES; i++)
		CHECK(p[i * PG] == (char)(i + 1) && p[i * PG + PG - 1] == (char)(i + 1));

	p[2 * PG] = 'd';
	EXPECT(S3(SYS_madvise, a, PAGEOUT_PAGES * PG, MADV_PAGEOUT), 0);
	EXPECT(S4(SYS_pread64, fd, buf, 1, 2 * PG), 1);
	CHECK(buf[0] == 'd' && p[2 * PG] == 'd');

	OK(b, S6(SYS_mmap, 0, PAGEOUT_PAGES * PG, PROT_READ | PROT_WRITE,
		 MAP_PRIVATE, fd, 0));
	own = (volatile char *)b;
	own[3 * PG] = 'o';
	/* Shared by two page tables, and still not of the file. */
	EXPECT(child_reads(own + 3 * PG, 'o'), 0);
	EXPECT(S3(SYS_madvise, b, PAGEOUT_PAGES * PG, MADV_PAGEOUT), 0);
	CHECK(own[3 * PG] == 'o' && own[4 * PG] == 5 && p[3 * PG] == 4);
	EXPECT(S2(SYS_munmap, a, PAGEOUT_PAGES * PG), 0);
	EXPECT(S2(SYS_munmap, b, PAGEOUT_PAGES * PG), 0);
	EXPECT(S1(SYS_close, fd), 0);
	return CONF_PASS;
}

#define TMPFS_MAP (16L << 20)

/*
 * A mapping of a file of tmpfs has the pages of the file, not copies: both see
 * each other's bytes at once, and it takes its size in memory once.
 */
int mm_tmpfs_mapped_in_place(void)
{
	volatile char *p;
	char c = 0;
	long before;
	long after;
	long fd;
	long a;
	long i;

	OK(a, S3(SYS_mkdirat, AT_FDCWD, "t", 0755));
	EXPECT(S5(SYS_mount, "none", "t", "tmpfs", 0, 0), 0);
	OK(fd, conf_creat("t/f", ""));
	EXPECT(S2(SYS_ftruncate, fd, TMPFS_MAP), 0);
	OK(a, S6(SYS_mmap, 0, TMPFS_MAP, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0));
	p = (volatile char *)a;
	before = mem_free_kb();
	for (i = 0; i < TMPFS_MAP; i += (long)PG)
		p[i] = 'm';
	EXPECT(S3(SYS_msync, a, TMPFS_MAP, MS_SYNC), 0);
	after = mem_free_kb();
	rt_diag("kib", before - after);
	p[PG + 1] = 'x';
	EXPECT(S4(SYS_pread64, fd, &c, 1, PG + 1), 1);
	EXPECT(c, 'x');
	EXPECT(S4(SYS_pwrite64, fd, "y", 1, PG + 1), 1);
	EXPECT(p[PG + 1], 'y');
	/* Cut and grown again, the old bytes are gone from the mapping too. */
	EXPECT(S2(SYS_ftruncate, fd, PG), 0);
	EXPECT(S2(SYS_ftruncate, fd, TMPFS_MAP), 0);
	EXPECT(p[PG + 1], 0);
	EXPECT(p[0], 'm');
	EXPECT(S2(SYS_munmap, a, TMPFS_MAP), 0);
	S1(SYS_close, fd);
	EXPECT(S2(SYS_umount2, "t", 0), 0);
	CHECK(before - after < TMPFS_MAP / 1024 * 3 / 2);
	return CONF_PASS;
}

/*
 * A program maps a file larger than memory and uses all of it, for reading and
 * then for writing: what it does not use now makes room. The file has no blocks
 * for what is only read.
 */
int mm_mapped_file_over_memory(void)
{
	struct sysinfo si;
	struct statfs st;
	volatile long *p;
	long status = 0;
	long bytes;
	long pid;
	long fd;
	long a;
	long i;

	EXPECT(S1(SYS_sysinfo, &si), 0);
	bytes = ((long)si.totalram * (long)si.mem_unit / 4 * 5) / (long)PG * (long)PG;
	OK(fd, conf_creat("f", ""));
	EXPECT(S2(SYS_fstatfs, fd, &st), 0);
	if (st.f_type == TMPFS_MAGIC || S2(SYS_ftruncate, fd, bytes) != 0)
		return CONF_TCONF;
	pid = rt_fork();
	if (pid == 0)
	{
		a = S6(SYS_mmap, 0, bytes, PROT_READ, MAP_SHARED, fd, 0);
		if (a < 0)
			rt_exit(2);
		p = (volatile long *)a;
		for (i = 0; i < bytes / (long)PG; i++)
		{
			if (p[i * (PG / 8)] != 0)
				rt_exit(1);
		}
		rt_exit(0);
	}
	CHECK(pid > 0);
	EXPECT(conf_child_status(pid, (int *)&status, PRESSURE_WAIT_MS), pid);
	EXPECT(status, 0);
	EXPECT(S1(SYS_close, fd), 0);
	return CONF_PASS;
}

int mm_fork_cow_isolation(void)
{
	volatile char *p;
	int status = 0;
	long a;
	long pid;

	OK(a, map_anon(1, PROT_READ | PROT_WRITE));
	p = (volatile char *)a;
	p[0] = 'P';
	OK(pid, rt_fork());
	if (pid == 0)
	{
		rt_sleep_ms(50);
		if (p[0] != 'P')
			rt_exit(1);
		p[0] = 'C';
		rt_exit(0);
	}
	p[0] = 'Q';
	EXPECT(conf_child_status(pid, &status, WAIT_MS), pid);
	EXPECT(status, 0);
	CHECK(p[0] == 'Q');
	return CONF_PASS;
}

int mm_shared_anon_fork(void)
{
	volatile char *p;
	int status = 0;
	long a;
	long pid;

	OK(a, S6(SYS_mmap, 0, PG, PROT_READ | PROT_WRITE,
		 MAP_SHARED | MAP_ANONYMOUS, -1, 0));
	p = (volatile char *)a;
	p[0] = 'P';
	OK(pid, rt_fork());
	if (pid == 0)
	{
		p[0] = 'C';
		rt_exit(0);
	}
	EXPECT(conf_child_status(pid, &status, WAIT_MS), pid);
	CHECK(p[0] == 'C');
	return CONF_PASS;
}

int time_clock_gettime(void)
{
	struct timespec a;
	struct timespec b;

	EXPECT(S2(SYS_clock_gettime, CLOCK_MONOTONIC, &a), 0);
	EXPECT(S2(SYS_clock_gettime, CLOCK_MONOTONIC, &b), 0);
	CHECK(a.tv_nsec >= 0 && a.tv_nsec < 1000000000L);
	CHECK(b.tv_sec > a.tv_sec ||
	      (b.tv_sec == a.tv_sec && b.tv_nsec >= a.tv_nsec));
	EXPECT(S2(SYS_clock_gettime, CLOCK_REALTIME, &a), 0);
	/* QEMU's RTC follows the host clock: after 2020-09-13. */
	CHECK(a.tv_sec > 1600000000L);
	EXPECT(S2(SYS_clock_gettime, CLOCK_BOOTTIME, &a), 0);
	EXPECT(S2(SYS_clock_gettime, CLOCK_PROCESS_CPUTIME_ID, &a), 0);
	return CONF_PASS;
}

int time_clock_errors(void)
{
	struct timespec ts;

	EXPECT_ERR(S2(SYS_clock_gettime, 1000, &ts), EINVAL);
	EXPECT_ERR(S2(SYS_clock_gettime, CLOCK_MONOTONIC, 0), EFAULT);
	EXPECT_ERR(S2(SYS_clock_gettime, CLOCK_MONOTONIC, RT_KERNEL_ADDR_A),
		   EFAULT);
	return CONF_PASS;
}

int time_clock_getres(void)
{
	struct timespec ts = { 9, 9 };

	EXPECT(S2(SYS_clock_getres, CLOCK_MONOTONIC, &ts), 0);
	CHECK(ts.tv_sec == 0 && ts.tv_nsec > 0 && ts.tv_nsec <= 10000000L);
	EXPECT(S2(SYS_clock_getres, CLOCK_REALTIME, 0), 0);
	EXPECT_ERR(S2(SYS_clock_getres, 1000, &ts), EINVAL);
	return CONF_PASS;
}

/*
 * Linux clocks read a cycle counter, not the tick: CLOCK_MONOTONIC moves in
 * nanoseconds between two ticks and clock_getres() reports the hrtimer
 * resolution (1 ns); only the COARSE clocks keep the tick resolution.
 */
int time_clock_hres(void)
{
	struct timespec ts = { 9, 9 };
	int sub_ms = 0;
	int i;

	for (i = 0; i < 4000 && !sub_ms; i++)
	{
		EXPECT(S2(SYS_clock_gettime, CLOCK_MONOTONIC, &ts), 0);
		sub_ms = ts.tv_nsec % 1000000L != 0;
	}
	CHECK(sub_ms);
	EXPECT(S2(SYS_clock_getres, CLOCK_MONOTONIC, &ts), 0);
	CHECK(ts.tv_sec == 0 && ts.tv_nsec == 1);
	EXPECT(S2(SYS_clock_getres, CLOCK_MONOTONIC_COARSE, &ts), 0);
	CHECK(ts.tv_sec == 0 && ts.tv_nsec >= 1000000L);
	return CONF_PASS;
}

/* CLOCK_REALTIME_COARSE is the wall clock at tick resolution. */
int time_realtime_coarse(void)
{
	struct timespec fine;
	struct timespec coarse;

	EXPECT(S2(SYS_clock_gettime, CLOCK_REALTIME_COARSE, &coarse), 0);
	EXPECT(S2(SYS_clock_gettime, CLOCK_REALTIME, &fine), 0);
	CHECK(fine.tv_sec - coarse.tv_sec >= 0 && fine.tv_sec - coarse.tv_sec <= 1);
	EXPECT(S2(SYS_clock_gettime, CLOCK_MONOTONIC_COARSE, &coarse), 0);
	EXPECT(S2(SYS_clock_gettime, CLOCK_MONOTONIC, &fine), 0);
	CHECK(fine.tv_sec - coarse.tv_sec >= 0 && fine.tv_sec - coarse.tv_sec <= 1);
	return CONF_PASS;
}

/*
 * clock_settime(2)/settimeofday(2) step CLOCK_REALTIME (CAP_SYS_TIME; the
 * suite runs as root); CLOCK_MONOTONIC cannot be set. The clock is put
 * back right after.
 */
int time_settime(void)
{
	struct timespec before;
	struct timespec ts;
	struct timeval tv;

	EXPECT(S2(SYS_clock_gettime, CLOCK_REALTIME, &before), 0);
	ts = before;
	ts.tv_sec += 1000;
	EXPECT(S2(SYS_clock_settime, CLOCK_REALTIME, &ts), 0);
	EXPECT(S2(SYS_clock_gettime, CLOCK_REALTIME, &ts), 0);
	EXPECT(S2(SYS_clock_settime, CLOCK_REALTIME, &before), 0);
	CHECK(ts.tv_sec - before.tv_sec >= 1000 && ts.tv_sec - before.tv_sec <= 1001);
	tv.tv_sec = before.tv_sec + 2000;
	tv.tv_usec = 0;
	EXPECT(S2(SYS_settimeofday, &tv, 0), 0);
	EXPECT(S2(SYS_clock_gettime, CLOCK_REALTIME, &ts), 0);
	tv.tv_sec = before.tv_sec + (ts.tv_sec - before.tv_sec - 2000);
	EXPECT(S2(SYS_settimeofday, &tv, 0), 0);
	CHECK(ts.tv_sec - before.tv_sec >= 2000 && ts.tv_sec - before.tv_sec <= 2001);
	EXPECT(S2(SYS_settimeofday, 0, 0), 0);
	EXPECT_ERR(S2(SYS_clock_settime, CLOCK_MONOTONIC, &before), EINVAL);
	ts.tv_nsec = 1000000000L;
	EXPECT_ERR(S2(SYS_clock_settime, CLOCK_REALTIME, &ts), EINVAL);
	EXPECT_ERR(S2(SYS_clock_settime, CLOCK_REALTIME, 0), EFAULT);
	return CONF_PASS;
}

int time_nanosleep(void)
{
	struct timespec req = { 0, 30000000L };
	long t0;
	long t1;

	OK(t0, rt_now_ms());
	EXPECT(S2(SYS_nanosleep, &req, 0), 0);
	OK(t1, rt_now_ms());
	CHECK(t1 - t0 >= 29);
	rt_diag("slept_ms", t1 - t0);
	req.tv_nsec = 1000000000L;
	EXPECT_ERR(S2(SYS_nanosleep, &req, 0), EINVAL);
	req.tv_sec = -1;
	req.tv_nsec = 0;
	EXPECT_ERR(S2(SYS_nanosleep, &req, 0), EINVAL);
	EXPECT_ERR(S2(SYS_nanosleep, 0, 0), EFAULT);
	return CONF_PASS;
}

int time_gettimeofday(void)
{
	struct timeval tv;
	struct timespec ts;

	EXPECT(S2(SYS_gettimeofday, &tv, 0), 0);
	EXPECT(S2(SYS_clock_gettime, CLOCK_REALTIME, &ts), 0);
	CHECK(tv.tv_usec >= 0 && tv.tv_usec < 1000000L);
	CHECK(ts.tv_sec - tv.tv_sec >= 0 && ts.tv_sec - tv.tv_sec <= 1);
	return CONF_PASS;
}

/*
 * time(2), x86_64 only (the generic table has no time): the seconds of
 * CLOCK_REALTIME, also stored at a non-NULL @tloc; a bad @tloc is EFAULT.
 * glibc's time() and iproute2's netlink sequence numbers come from it.
 */
int time_time(void)
{
#ifdef SYS_time
	struct timespec ts;
	long stored = 0;
	long t;

	EXPECT(S2(SYS_clock_gettime, CLOCK_REALTIME, &ts), 0);
	OK(t, S1(SYS_time, 0));
	CHECK(t - ts.tv_sec >= 0 && t - ts.tv_sec <= 1);
	OK(t, S1(SYS_time, &stored));
	EXPECT(stored, t);
	EXPECT_ERR(S1(SYS_time, 8), EFAULT);
	return CONF_PASS;
#else
	return CONF_TCONF;
#endif
}

/* Resident pages of this process: the second field of /proc/self/statm. */
static long resident_pages(void)
{
	char buf[128];
	long fd, n, i = 0, v = 0;

	fd = S4(SYS_openat, AT_FDCWD, "/proc/self/statm", O_RDONLY, 0);
	if (fd < 0)
	{
		(void)S3(SYS_mkdirat, AT_FDCWD, "/proc", 0555);
		(void)S5(SYS_mount, "proc", "/proc", "proc", 0, 0);
		fd = S4(SYS_openat, AT_FDCWD, "/proc/self/statm", O_RDONLY, 0);
	}
	if (fd < 0)
		return fd;
	n = S3(SYS_read, fd, buf, sizeof(buf) - 1);
	(void)S1(SYS_close, fd);
	if (n <= 0)
		return -EIO;
	buf[n] = '\0';
	while (buf[i] && buf[i] != ' ')
		i++;
	while (buf[i] == ' ')
		i++;
	for (; buf[i] >= '0' && buf[i] <= '9'; i++)
		v = v * 10 + (buf[i] - '0');
	return v;
}

/*
 * @pages of fresh memory at @a hold no page until touched; touching 100 of
 * them, or a read(2) into one, adds just those (with a few for tables and
 * this case's own stack and data).
 */
static int check_lazy(long a, long pages, long before)
{
	const long slack = 32;
	volatile char *p = (volatile char *)a;
	long now, i;
	int fds[2];

	OK(now, resident_pages());
	rt_diag("untouched=", now - before);
	CHECK(now - before < slack);
	for (i = 0; i < 100; i++)
		p[i * PG] = 1;
	OK(now, resident_pages());
	rt_diag("touched=", now - before);
	CHECK(now - before >= 100 && now - before < 100 + slack);

	/* The kernel writes to a page nobody touched; the rest reads zero. */
	EXPECT(S2(SYS_pipe2, fds, 0), 0);
	EXPECT(S3(SYS_write, fds[1], "xy", 2), 2);
	EXPECT(S3(SYS_read, fds[0], a + (pages - 1) * PG, 2), 2);
	CHECK(p[(pages - 1) * PG] == 'x' && p[(pages - 1) * PG + 1] == 'y');
	CHECK(p[(pages - 1) * PG + 2] == 0 && p[(pages - 2) * PG] == 0);
	(void)S1(SYS_close, fds[0]);
	(void)S1(SYS_close, fds[1]);
	return CONF_PASS;
}

int mm_anon_demand_paged(void)
{
	const long pages = 4096;
	long a, before;

	OK(before, resident_pages());
	OK(a, map_anon(pages, PROT_READ | PROT_WRITE));
	return check_lazy(a, pages, before);
}

int mm_brk_demand_paged(void)
{
	const long pages = 4096;
	long cur, start, before;

	OK(cur, S1(SYS_brk, 0));
	start = (cur + PG - 1) & ~(PG - 1);
	OK(before, resident_pages());
	EXPECT(S1(SYS_brk, start + pages * PG), start + pages * PG);
	return check_lazy(start, pages, before);
}

/*
 * Tens of megabytes of heap are all the program's, from where execve(2) put
 * the break: right after an image at a low address.
 */
int mm_brk_large(void)
{
	char *argv[] = { (char *)conf_self, (char *)"--probe", (char *)"heap", 0 };
	int status = 0;
	long pid = rt_fork();

	CHECK(pid >= 0);
	if (pid == 0)
	{
		S3(SYS_execve, conf_self, argv, 0);
		rt_exit(121);
	}
	EXPECT(conf_child_status(pid, &status, WAIT_MS), pid);
	CHECK(RT_EXITED(status));
	EXPECT(RT_EXITCODE(status), 0);
	return CONF_PASS;
}

/* The break's last page is usable to its end; the next one is not. */
int mm_brk_tail_page(void)
{
	long cur, start;

	OK(cur, S1(SYS_brk, 0));
	start = (cur + PG - 1) & ~(PG - 1);
	EXPECT(S1(SYS_brk, start + 16), start + 16);
	EXPECT(child_touch((volatile char *)(start + PG - 1), 1), 0);
	EXPECT(child_touch((volatile char *)(start + PG), 1), SIGSEGV);
	return CONF_PASS;
}

/* Fresh heap is not executable: calling into it is SIGSEGV at fetch. */
int mm_brk_not_executable(void)
{
	int status = 0;
	long cur, start, pid;

	OK(cur, S1(SYS_brk, 0));
	start = (cur + PG - 1) & ~(PG - 1);
	EXPECT(S1(SYS_brk, start + PG), start + PG);
	OK(pid, rt_fork());
	if (pid == 0)
	{
		((void (*)(void))start)();
		rt_exit(0);
	}
	EXPECT(conf_child_status(pid, &status, WAIT_MS), pid);
	CHECK(RT_SIGNALED(status) && RT_TERMSIG(status) == SIGSEGV);
	return CONF_PASS;
}

/* MAP_POPULATE asks for every page now. */
int mm_populate_resident(void)
{
	const long pages = 256;
	long a, before, now;

	OK(before, resident_pages());
	OK(a, S6(SYS_mmap, 0, pages * PG, PROT_READ | PROT_WRITE,
		 MAP_PRIVATE | MAP_ANONYMOUS | MAP_POPULATE, -1, 0));
	OK(now, resident_pages());
	CHECK(now - before >= pages);
	return CONF_PASS;
}

/* A shared page first touched after fork() is still the same page. */
int mm_shared_anon_noreserve_fork(void)
{
	volatile char *p;
	long a;

	OK(a, S6(SYS_mmap, 0, 2 * PG, PROT_READ | PROT_WRITE,
		 MAP_SHARED | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0));
	p = (volatile char *)a;
	EXPECT(child_touch(&p[PG], 1), 0);
	CHECK(p[PG] == 1);
	return CONF_PASS;
}

/*
 * One mapping may be as large as the address space allows: runtimes reserve
 * hundreds of MiB up front (a JVM heap) and touch little of it.
 */
int mm_large_reserve(void)
{
	const long len = 512L * 1024 * 1024;
	volatile char *p;
	long a;

	OK(a, S6(SYS_mmap, 0, len, PROT_READ | PROT_WRITE,
		 MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0));
	p = (volatile char *)a;
	p[0] = 1;
	p[len - 1] = 2;
	CHECK(p[0] == 1 && p[len / 2] == 0 && p[len - 1] == 2);
	EXPECT(S2(SYS_munmap, a, len), 0);
	return CONF_PASS;
}

/* What the SIGSEGV handler of mm_segv_handler_resumes saw. */
static volatile long g_segv_addr;
static volatile int g_segv_code;
static volatile int g_segv_count;

/* Note the fault, then let the access through. */
static void segv_open_page(int sig, siginfo_t *info, void *uctx)
{
	long page = (long)info->si_addr & ~(long)(PG - 1);

	(void)sig;
	(void)uctx;
	g_segv_addr = (long)info->si_addr;
	g_segv_code = info->si_code;
	g_segv_count++;
	(void)S3(SYS_mprotect, page, PG, PROT_READ);
}

/*
 * A handler that makes the faulting page readable and returns runs the
 * access again (the safepoint page of a runtime): si_code says the page
 * is mapped but forbidden, si_addr names the byte.
 */
int mm_segv_handler_resumes(void)
{
	struct ksigaction old;
	volatile char *p;
	long a;
	char c;

	OK(a, S6(SYS_mmap, 0, PG, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS, -1,
		 0));
	p = (volatile char *)a;
	g_segv_count = 0;
	EXPECT(rt_sigaction(SIGSEGV,
			    (void (*)(int))(void (*)(void))segv_open_page,
			    SA_SIGINFO, &old), 0);
	c = p[123];
	EXPECT(c, 0);
	EXPECT(g_segv_count, 1);
	EXPECT(g_segv_addr, a + 123);
	EXPECT(g_segv_code, SEGV_ACCERR);
	c = p[124];
	EXPECT(g_segv_count, 1);
	EXPECT(S4(SYS_rt_sigaction, SIGSEGV, &old, 0, 8), 0);
	EXPECT(S2(SYS_munmap, a, PG), 0);
	return CONF_PASS;
}

/*
 * An x86_64 process had supervisor leaves of kernel memory under this part
 * of its window until the kernel moved to the high half. The addresses must
 * behave as the hole Linux has there.
 */
#define LOW_VA 0x600000L
#define LOW_VA_END 0x800000L

static long map_low(long pages, int prot)
{
	return S6(SYS_mmap, LOW_VA, pages * PG, prot,
		  MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED, -1, 0);
}

/*
 * mprotect(2) of a page nobody touched gives zeros private to the process:
 * a store by one process is not seen by another at the same address.
 */
int mm_low_mprotect_private(void)
{
	volatile char *p = (volatile char *)LOW_VA;
	int status = 0;
	long pid;

	OK(pid, rt_fork());
	if (pid == 0)
	{
		if (map_low(2, PROT_NONE) != LOW_VA ||
		    S3(SYS_mprotect, LOW_VA, PG, PROT_READ | PROT_WRITE) != 0)
			rt_exit(2);
		p[0] = 1;
		if (S3(SYS_mprotect, LOW_VA + PG, PG, PROT_READ | PROT_WRITE) != 0)
			rt_exit(3);
		p[PG] = 0x5a;
		rt_exit(0);
	}
	EXPECT(conf_child_status(pid, &status, WAIT_MS), pid);
	CHECK(status == 0);
	EXPECT(map_low(2, PROT_NONE), LOW_VA);
	EXPECT(S3(SYS_mprotect, LOW_VA, PG, PROT_READ | PROT_WRITE), 0);
	p[0] = 1;
	EXPECT(S3(SYS_mprotect, LOW_VA + PG, PG, PROT_READ | PROT_WRITE), 0);
	CHECK(p[PG] == 0);
	return CONF_PASS;
}

/* read(2) into a page nobody touched, next to one that is in use. */
int mm_low_uaccess(void)
{
	volatile char *p = (volatile char *)LOW_VA;
	int fds[2];

	EXPECT(map_low(2, PROT_READ | PROT_WRITE), LOW_VA);
	p[0] = 1;
	EXPECT(S2(SYS_pipe2, fds, 0), 0);
	EXPECT(S3(SYS_write, fds[1], "z", 1), 1);
	EXPECT(S3(SYS_read, fds[0], LOW_VA + PG, 1), 1);
	CHECK(p[PG] == 'z' && p[PG + 1] == 0);
	return CONF_PASS;
}

/* The protection of the mapping holds there too. */
int mm_low_protection(void)
{
	volatile char *p = (volatile char *)LOW_VA;

	EXPECT(map_low(1, PROT_READ | PROT_WRITE), LOW_VA);
	p[0] = 1;
	EXPECT(S6(SYS_mmap, LOW_VA + PG, PG, PROT_NONE,
		  MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED, -1, 0), LOW_VA + PG);
	EXPECT(child_touch(&p[PG], 0), SIGSEGV);
	EXPECT(S3(SYS_mprotect, LOW_VA + PG, PG, PROT_READ), 0);
	EXPECT(child_touch(&p[PG], 0), 0);
	EXPECT(child_touch(&p[PG], 1), SIGSEGV);
	return CONF_PASS;
}

/* Memory nobody mapped is SIGSEGV, not a page of zeros. */
int mm_low_unmapped_segv(void)
{
	extern char __executable_start[];

	/* The runner itself, up to its heap, lies outside the window. */
	CHECK(S1(SYS_brk, 0) <= LOW_VA || (long)__executable_start >= LOW_VA_END);
	EXPECT(child_touch((volatile char *)LOW_VA, 0), SIGSEGV);
	EXPECT(child_touch((volatile char *)LOW_VA, 1), SIGSEGV);
	return CONF_PASS;
}

#define MIN_ADDR 0x10000L
#define FIRST_4M 0x400000L
#define MM_UID 65534

static long map_fixed(long addr, long len)
{
	return S6(SYS_mmap, addr, len, PROT_READ | PROT_WRITE,
		  MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED, -1, 0);
}

/*
 * From vm.mmap_min_addr up, every address is the program's: nothing of the
 * kernel lies in the first 4 MiB, where x86_64 loads its image.
 */
int mm_fixed_below_4m(void)
{
	volatile char *p = (volatile char *)0x100000L;
	int fds[2];
	long va;

	EXPECT(map_fixed(MIN_ADDR, FIRST_4M - MIN_ADDR), MIN_ADDR);
	for (va = MIN_ADDR; va < FIRST_4M; va += PG)
	{
		CHECK(*(volatile long *)va == 0);
		*(volatile long *)va = va;
	}
	for (va = MIN_ADDR; va < FIRST_4M; va += PG)
		CHECK(*(volatile long *)va == va);
	EXPECT(S2(SYS_pipe2, fds, 0), 0);
	EXPECT(S3(SYS_write, fds[1], "z", 1), 1);
	EXPECT(S3(SYS_read, fds[0], p, 1), 1);
	CHECK(*p == 'z');
	EXPECT(S2(SYS_munmap, MIN_ADDR, FIRST_4M - MIN_ADDR), 0);
	EXPECT(child_touch(p, 0), SIGSEGV);
	/* A free address below is honoured as a hint too. */
	EXPECT(S6(SYS_mmap, p, PG, PROT_READ, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0),
	       (long)p);
	return CONF_PASS;
}

/* Below vm.mmap_min_addr only CAP_SYS_RAWIO maps (security/commoncap.c). */
int mm_mmap_min_addr(void)
{
	int status = 0;
	long pid;

	EXPECT(map_fixed(MIN_ADDR / 2, PG), MIN_ADDR / 2);
	EXPECT(S2(SYS_munmap, MIN_ADDR / 2, PG), 0);
	OK(pid, rt_fork());
	if (pid == 0)
	{
		if (S3(SYS_setresuid, MM_UID, MM_UID, MM_UID) != 0)
			rt_exit(2);
		if (map_fixed(MIN_ADDR - PG, PG) != -EPERM)
			rt_exit(3);
		if (map_fixed(0, PG) != -EPERM)
			rt_exit(4);
		/* A lower hint is raised to the limit. */
		if (S6(SYS_mmap, PG, PG, PROT_READ, MAP_PRIVATE | MAP_ANONYMOUS,
		       -1, 0) != MIN_ADDR)
			rt_exit(5);
		rt_exit(0);
	}
	EXPECT(conf_child_status(pid, &status, WAIT_MS), pid);
	EXPECT(RT_EXITED(status) ? RT_EXITCODE(status) : -1, 0);
	return CONF_PASS;
}

static long swap_free_kb(void)
{
	struct sysinfo si;

	return S1(SYS_sysinfo, &si) == 0 ?
		       (long)(si.freeswap * si.mem_unit / 1024) : -1;
}

/* Pages @from to @from + @count of @p hold what swap_paging_out() put there. */
static int swap_pages_ok(const volatile unsigned char *p, long from, long count)
{
	long i;

	for (i = from; i < from + count; i++)
	{
		if (p[i * PG] != (unsigned char)(i + 1) ||
		    p[i * PG + PG - 1] != (unsigned char)(i + 1))
			return 0;
	}
	return 1;
}

/* With the swap area @area on: every way a page leaves and comes back. */
static int swap_paging_out(const char *area)
{
	long total = swap_free_kb();
	long kb = PG / 1024;
	volatile unsigned char *p;
	int fds[2];
	long a;
	long i;

	CHECK(total > 0);
	OK(a, map_anon(SWAP_PAGES, PROT_READ | PROT_WRITE));
	p = (volatile unsigned char *)a;
	for (i = 0; i < SWAP_PAGES; i++)
		p[i * PG] = p[i * PG + PG - 1] = (unsigned char)(i + 1);
	/* Page by page below: no readahead (MADV_RANDOM, as on Linux). */
	EXPECT(S3(SYS_madvise, a, SWAP_PAGES * PG, MADV_RANDOM), 0);
	EXPECT(S3(SYS_mprotect, a + PG, PG, PROT_READ), 0);
	EXPECT(S3(SYS_madvise, a, SWAP_PAGES * PG, MADV_PAGEOUT), 0);
	EXPECT(swap_free_kb(), total - SWAP_PAGES * kb);

	/* A fault brings one back, and frees its slot. */
	CHECK(swap_pages_ok(p, 0, 1));
	EXPECT(swap_free_kb(), total - (SWAP_PAGES - 1) * kb);
	/* So does the kernel, for a system call. */
	EXPECT(S2(SYS_pipe2, fds, 0), 0);
	EXPECT(S3(SYS_write, fds[1], a + 2 * PG, 16), 16);
	S1(SYS_close, fds[0]);
	S1(SYS_close, fds[1]);
	/* A child reads its own copy; the parent's stays out. */
	EXPECT(child_reads((volatile char *)(a + 3 * PG), 4), 0);
	CHECK(swap_pages_ok(p, 3, 1));
	/* What is unmapped needs no slot. */
	EXPECT(S2(SYS_munmap, a + 4 * PG, 4 * PG), 0);
	EXPECT(swap_free_kb(), total - (SWAP_PAGES - 7) * kb);
	/* Taken from before the area goes; the rest comes back with it. */
	EXPECT(S3(SYS_mprotect, a + 8 * PG, PG, PROT_NONE), 0);
	EXPECT(S1(SYS_swapoff, area), 0);
	EXPECT(swap_free_kb(), 0);
	CHECK(swap_pages_ok(p, 9, SWAP_PAGES - 9));
	CHECK(swap_pages_ok(p, 1, 1));
	EXPECT(child_touch((volatile char *)(a + PG), 1), SIGSEGV);
	EXPECT(child_touch((volatile char *)(a + 8 * PG), 0), SIGSEGV);
	EXPECT(S3(SYS_mprotect, a + 8 * PG, PG, PROT_READ), 0);
	CHECK(swap_pages_ok(p, 8, 1));
	EXPECT(S2(SYS_munmap, a, SWAP_PAGES * PG), 0);
	return CONF_PASS;
}

/*
 * The same for the pages of a file in memory, which are the file's: they come
 * back for read(2) and write(2) as for a mapping, and go when the file shrinks.
 */
static int swap_file_pages_out(const char *area)
{
	static char buf[PG];
	long total = swap_free_kb();
	long kb = PG / 1024;
	volatile unsigned char *p;
	long fd;
	long id;
	long a;
	long i;

	OK(fd, S2(SYS_memfd_create, "swap", 0));
	EXPECT(S2(SYS_ftruncate, fd, SWAP_PAGES * PG), 0);
	OK(a, S6(SYS_mmap, 0, SWAP_PAGES * PG, PROT_READ | PROT_WRITE, MAP_SHARED,
		 fd, 0));
	p = (volatile unsigned char *)a;
	for (i = 0; i < SWAP_PAGES; i++)
		p[i * PG] = p[i * PG + PG - 1] = (unsigned char)(i + 1);
	EXPECT(S3(SYS_madvise, a, SWAP_PAGES * PG, MADV_RANDOM), 0);
	EXPECT(S3(SYS_madvise, a, SWAP_PAGES * PG, MADV_PAGEOUT), 0);
	EXPECT(swap_free_kb(), total - SWAP_PAGES * kb);

	CHECK(swap_pages_ok(p, 0, 1));
	EXPECT(S4(SYS_pread64, fd, buf, PG, PG), PG);
	CHECK(buf[0] == 2 && buf[PG - 1] == 2);
	EXPECT(S4(SYS_pwrite64, fd, "w", 1, 2 * PG + 1), 1);
	CHECK(swap_pages_ok(p, 2, 1) && p[2 * PG + 1] == 'w');
	EXPECT(swap_free_kb(), total - (SWAP_PAGES - 3) * kb);
	/* A child has the same page, not its own. */
	EXPECT(child_reads((volatile char *)(a + 3 * PG), 4), 0);
	EXPECT(swap_free_kb(), total - (SWAP_PAGES - 4) * kb);
	/* Half a page is left of the last one, and zeros after it. */
	EXPECT(S2(SYS_ftruncate, fd, (SWAP_PAGES - 8) * PG - PG / 2), 0);
	EXPECT(S2(SYS_ftruncate, fd, SWAP_PAGES * PG), 0);
	i = SWAP_PAGES - 9;
	CHECK(p[i * PG] == i + 1 && p[i * PG + PG - 1] == 0 && p[(i + 1) * PG] == 0);
	EXPECT(swap_free_kb(), total - (SWAP_PAGES - 13) * kb);

	/* A segment that is locked stays. */
	OK(id, S3(SYS_shmget, IPC_PRIVATE, 4 * PG, IPC_CREAT | 0600));
	OK(i, S3(SYS_shmat, id, 0, 0));
	((volatile char *)i)[0] = 's';
	EXPECT(S3(SYS_shmctl, id, SHM_LOCK, 0), 0);
	EXPECT(S3(SYS_madvise, i, 4 * PG, MADV_PAGEOUT), 0);
	EXPECT(swap_free_kb(), total - (SWAP_PAGES - 13) * kb);
	EXPECT(S3(SYS_shmctl, id, SHM_UNLOCK, 0), 0);
	EXPECT(S3(SYS_madvise, i, 4 * PG, MADV_PAGEOUT), 0);
	EXPECT(swap_free_kb(), total - (SWAP_PAGES - 12) * kb);
	EXPECT(S3(SYS_shmctl, id, IPC_RMID, 0), 0);

	EXPECT(S1(SYS_swapoff, area), 0);
	CHECK(((volatile char *)i)[0] == 's');
	EXPECT(S1(SYS_shmdt, i), 0);
	CHECK(swap_pages_ok(p, 0, SWAP_PAGES - 9));
	EXPECT(S2(SYS_munmap, a, SWAP_PAGES * PG), 0);
	EXPECT(S1(SYS_close, fd), 0);
	return CONF_PASS;
}

/* mkswap(8) on @fd, for @pages pages; @page is a zeroed page. */
static int swap_make(long fd, char *page, unsigned int pages)
{
	unsigned int *info = (unsigned int *)(page + 1024);
	int i;

	info[0] = 1;
	info[1] = pages;
	for (i = 0; i < 10; i++)
		page[PG - 10 + i] = "SWAPSPACE2"[i];
	EXPECT(S4(SYS_pwrite64, fd, page, PG, 0), PG);
	return CONF_PASS;
}

/* @paging_out with a disk of the guest as its swap area. */
static int swap_on_disk(int (*paging_out)(const char *area))
{
	static const char *const disks[] = { "/dev/hdb", "/dev/vdb" };
	long size = (SWAP_PAGES + 1) * PG;
	const char *area;
	long saved;
	long page;
	long dev;
	int result;

	if (!conf_guest)
		return CONF_TCONF;
	area = disks[0];
	dev = S4(SYS_openat, AT_FDCWD, area, O_RDWR, 0);
	if (dev < 0)
	{
		area = disks[1];
		dev = S4(SYS_openat, AT_FDCWD, area, O_RDWR, 0);
	}
	if (dev < 0)
		return CONF_TCONF;
	/* The disk has a filesystem other cases use: put it back after. */
	OK(saved, map_anon(SWAP_PAGES + 1, PROT_READ | PROT_WRITE));
	EXPECT(S4(SYS_pread64, dev, saved, size, 0), size);
	OK(page, map_anon(1, PROT_READ | PROT_WRITE));
	EXPECT(swap_make(dev, (char *)page, SWAP_PAGES), CONF_PASS);
	EXPECT(S2(SYS_swapon, area, 0), 0);
	result = paging_out(area);
	S1(SYS_swapoff, area);
	EXPECT(S4(SYS_pwrite64, dev, saved, size, 0), size);
	EXPECT(S1(SYS_fsync, dev), 0);
	EXPECT(S1(SYS_close, dev), 0);
	EXPECT(S2(SYS_munmap, saved, size), 0);
	EXPECT(S2(SYS_munmap, page, PG), 0);
	return result;
}

/* Pages go to a swap area and come back as they were, protection included. */
int mm_swap_pageout(void)
{
	return swap_on_disk(swap_paging_out);
}

int mm_swap_shared_memory(void)
{
	return swap_on_disk(swap_file_pages_out);
}

/*
 * A disk the run gave the swap case: blank, and as large as it needs.
 * Its name goes to @name; the descriptor, or -1.
 */
static long pressure_disk(const char **name, unsigned char *page)
{
	static const char *const disks[] = { "/dev/vda", "/dev/vdb", "/dev/vdc",
					     "/dev/vdd", "/dev/vde" };
	unsigned long long size;
	unsigned int i;
	long fd;
	long j;

	for (i = 0; i < sizeof(disks) / sizeof(disks[0]); i++)
	{
		fd = S4(SYS_openat, AT_FDCWD, disks[i], O_RDWR, 0);
		if (fd < 0)
			continue;
		if (S3(SYS_ioctl, fd, 0x80081272UL, &size) == 0 && /* BLKGETSIZE64 */
		    size >= (unsigned long long)PRESSURE_DISK_MIN &&
		    S4(SYS_pread64, fd, page, PG, 0) == (long)PG)
		{
			for (j = 0; j < (long)PG && !page[j]; j++)
				;
			if (j == (long)PG)
			{
				*name = disks[i];
				return fd;
			}
		}
		S1(SYS_close, fd);
	}
	return -1;
}

/* Stop swapping to the disk @fd and leave it blank for the next case. */
static int pressure_disk_done(long fd, const char *name, unsigned char *page)
{
	EXPECT(S1(SYS_swapoff, name), 0);
	rt_fill(page, 0, PG);
	EXPECT(S4(SYS_pwrite64, fd, page, PG, 0), PG);
	EXPECT(S1(SYS_fsync, fd), 0);
	EXPECT(S1(SYS_close, fd), 0);
	return CONF_PASS;
}

/* What the workers share. */
struct pressure
{
	long swapped;		/* swap was seen in use */
	long written;		/* workers that wrote all their pages */
};

/*
 * One of the workers: @pages pages of its own, each written with its
 * number, then read back twice while the others push them out. None reads
 * before all have written: one that ended early would give its RAM back, and
 * the rest would fit without swap. 0 when all came back.
 */
static int pressure_worker(long pages, long salt, struct pressure *shared)
{
	volatile long *p;
	struct sysinfo si;
	long a;
	long pass;
	long i;

	a = S6(SYS_mmap, 0, pages * PG, PROT_READ | PROT_WRITE,
	       MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
	if (a < 0)
		return 2;
	p = (volatile long *)a;
	for (i = 0; i < pages; i++)
	{
		p[i * (PG / 8)] = salt + i;
		p[i * (PG / 8) + PG / 8 - 1] = ~(salt + i);
	}
	__atomic_add_fetch(&shared->written, 1, __ATOMIC_ACQ_REL);
	for (i = 0; __atomic_load_n(&shared->written, __ATOMIC_ACQUIRE) < PRESSURE_WORKERS; i++)
	{
		if (i == PRESSURE_BARRIER_MS / 10)
			return 3;
		rt_sleep_ms(10);
	}
	if (S1(SYS_sysinfo, &si) == 0 && si.freeswap < si.totalswap)
		__atomic_store_n(&shared->swapped, 1, __ATOMIC_RELEASE);
	for (pass = 0; pass < 2; pass++)
	{
		/* TAP diagnostics: the runner sees the slow work go on. */
		(void)S3(SYS_write, 1, "# mm_swap_pressure: a worker reads back\n", 40);
		for (i = 0; i < pages; i++)
		{
			if (p[i * (PG / 8)] != salt + i ||
			    p[i * (PG / 8) + PG / 8 - 1] != ~(salt + i))
				return 1;
		}
		if (S1(SYS_sysinfo, &si) == 0 && si.freeswap < si.totalswap)
			__atomic_store_n(&shared->swapped, 1, __ATOMIC_RELEASE);
	}
	return 0;
}

/*
 * Memory pressure, not advice: workers that together ask more than the
 * free RAM run only because reclaim moves their pages to swap and faults
 * bring them back, each as it was. None may be killed for memory.
 */
int mm_swap_pressure(void)
{
	long pids[PRESSURE_WORKERS];
	struct pressure *shared;
	struct sysinfo si;
	const char *area = NULL;
	long swap_pages;
	long shared_page;
	long pages;
	long page;
	long fd;
	int status;
	int result = CONF_PASS;
	int i;

	if (!conf_guest)
		return CONF_TCONF;
	OK(page, map_anon(1, PROT_READ | PROT_WRITE));
	fd = pressure_disk(&area, (unsigned char *)page);
	if (fd < 0)
		return CONF_TCONF;
	swap_pages = PRESSURE_DISK_MIN / PG - 1;
	EXPECT(swap_make(fd, (char *)page, (unsigned int)swap_pages), CONF_PASS);
	EXPECT(S1(SYS_fsync, fd), 0);
	EXPECT(S2(SYS_swapon, area, 0), 0);
	OK(i, S1(SYS_sysinfo, &si));
	pages = (long)((si.freeram * si.mem_unit + PRESSURE_EXTRA) / PG / PRESSURE_WORKERS);
	/* Room to spare in swap: what does not fit in RAM must fit there. */
	CHECK((long)(PRESSURE_EXTRA / PG) < swap_pages / 2);
	OK(shared_page, S6(SYS_mmap, 0, PG, PROT_READ | PROT_WRITE,
			   MAP_SHARED | MAP_ANONYMOUS, -1, 0));
	shared = (struct pressure *)shared_page;
	for (i = 0; i < PRESSURE_WORKERS; i++)
	{
		pids[i] = rt_fork();
		if (pids[i] == 0)
			rt_exit(pressure_worker(pages, (long)(i + 1) << 40, shared));
	}
	for (i = 0; i < PRESSURE_WORKERS; i++)
	{
		status = 0;
		/* The wait status: a worker killed for memory shows its signal. */
		if (pids[i] < 0 ||
		    conf_child_status(pids[i], &status, PRESSURE_WAIT_MS) != pids[i])
			status = -1;
		if (conf_check(status, 0, "pressure worker wait status", __LINE__))
			result = CONF_FAIL;
	}
	if (conf_check_cond(shared->swapped != 0, "swap in use under pressure", __LINE__))
		result = CONF_FAIL;
	/*
	 * The slots of the workers are free again: swapoff(2) brings back what
	 * the memory files of others have there, and waits for ever for the rest.
	 */
	EXPECT(pressure_disk_done(fd, area, (unsigned char *)page), CONF_PASS);
	EXPECT(S2(SYS_munmap, shared_page, PG), 0);
	EXPECT(S2(SYS_munmap, page, PG), 0);
	return result;
}

/*
 * More than there is: OVERLOAD_HOGS tasks that together write to more memory
 * than the free RAM and all of the swap. One has to be killed for it, soon,
 * and meanwhile the rest of the system answers: a task that starts another,
 * which writes to new pages of its own and has the kernel write to more,
 * takes OVERLOAD_ANSWER_MS at most and sees no error.
 */

/* Writes its pages over and over, out of order, until something kills it. */
static void overload_hog(long pages)
{
	unsigned long at = 1;
	volatile long *p;
	long a = map_anon(pages, PROT_READ | PROT_WRITE);

	/* The run fails if memory runs out for any other name. */
	if (a < 0 || S5(SYS_prctl, PR_SET_NAME, "conf-oom", 0, 0, 0) != 0)
		rt_exit(2);
	p = (volatile long *)a;
	for (;;)
	{
		at = at * 6364136223846793005UL + 1442695040888963407UL;
		p[(at >> 33) % (unsigned long)pages * (PG / 8)] = (long)at;
	}
}

/* How long a new task and its new pages take, in ms, or an error. */
static long overload_probe(void)
{
	long start = rt_now_ms();
	int status = 0;
	long pid = rt_fork();
	long a;
	long i;

	if (pid < 0)
		return pid;
	if (pid == 0)
	{
		a = map_anon(2 * OVERLOAD_PROBE_PAGES, PROT_READ | PROT_WRITE);
		if (a < 0)
			rt_exit((int)-a);
		for (i = 0; i < 2 * OVERLOAD_PROBE_PAGES; i += 2)
		{
			long r = S2(SYS_clock_gettime, CLOCK_MONOTONIC, a + i * PG);

			if (r < 0)
				rt_exit((int)-r);
			*(volatile long *)(a + (i + 1) * PG) = i;
		}
		rt_exit(0);
	}
	if (conf_child_status(pid, &status, OVERLOAD_KILL_MS) != pid)
		return -ETIMEDOUT;
	if (!RT_EXITED(status) || RT_EXITCODE(status) != 0 || start < 0)
		return RT_EXITED(status) && RT_EXITCODE(status) ? -RT_EXITCODE(status) : -EFAULT;
	return rt_now_ms() - start;
}

int mm_overload_kills_and_answers(void)
{
	long pids[OVERLOAD_HOGS];
	struct sysinfo si;
	const char *area = NULL;
	char line[96];
	long slowest = 0;
	long killed = 0;
	long start;
	long pages;
	long page;
	long fd;
	long ms;
	long pid;
	int status = 0;
	int i;

	if (!conf_guest)
		return CONF_TCONF;
	OK(page, map_anon(1, PROT_READ | PROT_WRITE));
	fd = pressure_disk(&area, (unsigned char *)page);
	if (fd < 0)
		return CONF_TCONF;
	EXPECT(swap_make(fd, (char *)page, (unsigned int)(PRESSURE_DISK_MIN / PG - 1)), CONF_PASS);
	EXPECT(S2(SYS_swapon, area, 0), 0);
	OK(i, S1(SYS_sysinfo, &si));
	pages = (long)((si.freeram + si.freeswap) * si.mem_unit / PG) * 3 / 2 / OVERLOAD_HOGS;
	start = rt_now_ms();
	for (i = 0; i < OVERLOAD_HOGS; i++)
	{
		pids[i] = rt_fork();
		if (pids[i] == 0)
			overload_hog(pages);
	}
	while (!killed && rt_now_ms() - start < OVERLOAD_KILL_MS)
	{
		ms = overload_probe();
		if (ms < 0 || ms > slowest)
			slowest = ms;
		if (ms < 0)
			break;
		pid = rt_wait(-1, &status, WNOHANG);
		if (pid > 0)
			killed = rt_now_ms() - start;
		for (i = 0; i < OVERLOAD_HOGS; i++)
		{
			if (pids[i] == pid)
				pids[i] = 0;
		}
		rt_sleep_ms(20);
	}
	for (i = 0; i < OVERLOAD_HOGS; i++)
	{
		if (pids[i] > 0)
		{
			(void)S2(SYS_kill, pids[i], SIGKILL);
			(void)rt_wait(pids[i], NULL, 0);
		}
	}
	line[0] = '\0';
	rt_cat(line, sizeof(line), "# mm_overload: killed after ms ");
	rt_catn(line, sizeof(line), killed);
	rt_cat(line, sizeof(line), ", slowest answer ms ");
	rt_catn(line, sizeof(line), slowest);
	rt_cat(line, sizeof(line), "\n");
	(void)S3(SYS_write, 1, line, rt_strlen(line));
	EXPECT(pressure_disk_done(fd, area, (unsigned char *)page), CONF_PASS);
	EXPECT(S2(SYS_munmap, page, PG), 0);
	CHECK(killed > 0);
	CHECK(RT_SIGNALED(status) && RT_TERMSIG(status) == SIGKILL);
	CHECK(slowest >= 0 && slowest <= OVERLOAD_ANSWER_MS);
	return CONF_PASS;
}

static void overload_reap(long pid)
{
	if (pid <= 0)
		return;
	(void)S2(SYS_kill, pid, SIGKILL);
	(void)rt_wait(pid, NULL, 0);
}

/*
 * A disk that is read stays in the RAM nobody uses, all of it, and a program
 * that wants that RAM gets it without a fork or a page fault failing.
 */
int mm_cache_uses_free_ram(void)
{
	const long chunk = 16 * PG;
	const char *name = NULL;
	struct sysinfo full;
	struct sysinfo after;
	long begin;
	long worst = 0;
	long bytes;
	long held;
	long page;
	long fd;
	long a;
	long b;
	long i;

	if (!conf_guest)
		return CONF_TCONF;
	OK(page, map_anon(16, PROT_READ | PROT_WRITE));
	fd = pressure_disk(&name, (unsigned char *)page);
	if (fd < 0)
		return CONF_TCONF;
	/* Half of the RAM is a program's: the disk does not fit in the rest. */
	EXPECT(S1(SYS_sysinfo, &full), 0);
	held = (long)(full.totalram * full.mem_unit / 2) & ~(PG - 1);
	OK(b, map_anon(held / PG, PROT_READ | PROT_WRITE));
	for (i = 0; i < held; i += PG)
		*(volatile char *)(b + i) = 1;
	for (i = 0; S4(SYS_pread64, fd, page, chunk, i) == chunk; i += chunk)
		;
	EXPECT(S1(SYS_sysinfo, &full), 0);
	rt_diag("total_kb=", (long)(full.totalram * full.mem_unit / 1024));
	rt_diag("free_kb=", (long)(full.freeram * full.mem_unit / 1024));
	rt_diag("cache_pages=", (long)full.bufferram);

	bytes = (long)(full.totalram * full.mem_unit / 4) & ~(PG - 1);
	OK(a, map_anon(bytes / PG, PROT_READ | PROT_WRITE));
	for (i = 0; i < bytes; i += PG)
	{
		begin = rt_now_ms();
		*(volatile char *)(a + i) = 1;
		begin = rt_now_ms() - begin;
		worst = begin > worst ? begin : worst;
	}
	rt_diag("worst_touch_ms=", worst);
	EXPECT(S1(SYS_sysinfo, &after), 0);
	EXPECT(S2(SYS_munmap, a, bytes), 0);
	EXPECT(S2(SYS_munmap, b, held), 0);
	EXPECT(S1(SYS_close, fd), 0);
	EXPECT(S2(SYS_munmap, page, chunk), 0);
	CHECK(full.freeram <= full.totalram / 16);
	CHECK(after.bufferram < full.bufferram);
	return CONF_PASS;
}

static long own_oom_score(void)
{
	char buf[16];
	long score = 0;
	long fd = S4(SYS_openat, AT_FDCWD, "/proc/self/oom_score", O_RDONLY, 0);
	long n;
	long i;

	if (fd < 0)
		return fd;
	n = S3(SYS_read, fd, buf, sizeof(buf));
	(void)S1(SYS_close, fd);
	for (i = 0; i < n && buf[i] >= '0' && buf[i] <= '9'; i++)
		score = score * 10 + (buf[i] - '0');
	return score;
}

/* What went to swap is still the program's (Linux oom_badness()). */
int mm_oom_score_counts_swap(void)
{
	const long bytes = PRESSURE_DISK_MIN * 2 / 3;
	const char *area = NULL;
	long before;
	long after;
	long page;
	long none;
	long fd;
	long a;
	long i;

	if (!conf_guest)
		return CONF_TCONF;
	OK(page, map_anon(1, PROT_READ | PROT_WRITE));
	fd = pressure_disk(&area, (unsigned char *)page);
	if (fd < 0)
		return CONF_TCONF;
	EXPECT(swap_make(fd, (char *)page, (unsigned int)(PRESSURE_DISK_MIN / PG - 1)), CONF_PASS);
	EXPECT(S2(SYS_swapon, area, 0), 0);
	none = own_oom_score();
	OK(a, map_anon(bytes / PG, PROT_READ | PROT_WRITE));
	for (i = 0; i < bytes; i += PG)
		*(volatile char *)(a + i) = 1;
	before = own_oom_score();
	EXPECT(S3(SYS_madvise, a, bytes, MADV_PAGEOUT), 0);
	after = own_oom_score();
	EXPECT(S2(SYS_munmap, a, bytes), 0);
	EXPECT(pressure_disk_done(fd, area, (unsigned char *)page), CONF_PASS);
	EXPECT(S2(SYS_munmap, page, PG), 0);
	CHECK(before > none);
	CHECK(after >= before - 2);
	return CONF_PASS;
}

/* fork(2) until it fails or the parent ends it: the errno it got. */
static void overload_forker(void)
{
	long pid;

	/* Not the one to kill: it is small, and its answer is the test. */
	for (;;)
	{
		pid = rt_fork();
		if (pid == 0)
			rt_exit(0);
		if (pid < 0)
			rt_exit((int)-pid);
		(void)rt_wait(pid, NULL, 0);
	}
}

/*
 * A small allocation of the kernel does not fail while there is a process to
 * kill (Linux __alloc_pages_slowpath()): fork(2) waits for the memory of the
 * victim when RAM and swap are full, it does not answer ENOMEM.
 */
int mm_overload_fork_waits(void)
{
	long hogs[OVERLOAD_HOGS];
	long forkers[OVERLOAD_FORKERS];
	struct sysinfo si;
	const char *area = NULL;
	long failed = 0;
	long killed = 0;
	long start;
	long pages;
	long page;
	long fd;
	long pid;
	int status = 0;
	int i;

	if (!conf_guest)
		return CONF_TCONF;
	OK(page, map_anon(1, PROT_READ | PROT_WRITE));
	fd = pressure_disk(&area, (unsigned char *)page);
	if (fd < 0)
		return CONF_TCONF;
	EXPECT(swap_make(fd, (char *)page, (unsigned int)(OVERLOAD_FORK_SWAP / PG - 1)), CONF_PASS);
	EXPECT(S2(SYS_swapon, area, 0), 0);
	OK(i, S1(SYS_sysinfo, &si));
	pages = (long)((si.freeram + si.freeswap) * si.mem_unit / PG) * 3 / 2 / OVERLOAD_HOGS;
	for (i = 0; i < OVERLOAD_HOGS; i++)
	{
		hogs[i] = rt_fork();
		if (hogs[i] == 0)
			overload_hog(pages);
	}
	for (i = 0; i < OVERLOAD_FORKERS; i++)
	{
		forkers[i] = rt_fork();
		if (forkers[i] == 0)
			overload_forker();
	}
	start = rt_now_ms();
	while (killed < OVERLOAD_FORK_KILLS && !failed && rt_now_ms() - start < OVERLOAD_KILL_MS)
	{
		pid = rt_wait(-1, &status, WNOHANG);
		if (pid <= 0)
		{
			rt_sleep_ms(20);
			continue;
		}
		for (i = 0; i < OVERLOAD_HOGS; i++)
		{
			if (hogs[i] == pid)
			{
				hogs[i] = 0;
				killed++;
			}
		}
		for (i = 0; i < OVERLOAD_FORKERS; i++)
		{
			if (forkers[i] == pid)
			{
				forkers[i] = 0;
				failed = RT_EXITED(status) ? RT_EXITCODE(status) : -1;
			}
		}
	}
	for (i = 0; i < OVERLOAD_FORKERS; i++)
		overload_reap(forkers[i]);
	for (i = 0; i < OVERLOAD_HOGS; i++)
		overload_reap(hogs[i]);
	EXPECT(pressure_disk_done(fd, area, (unsigned char *)page), CONF_PASS);
	EXPECT(S2(SYS_munmap, page, PG), 0);
	EXPECT(failed, 0);
	CHECK(killed == OVERLOAD_FORK_KILLS);
	return CONF_PASS;
}

/* Does /proc/swaps hold @want? */
static int swaps_has(const char *want)
{
	static char text[2048];
	size_t wl = rt_strlen(want);
	long fd = S4(SYS_openat, AT_FDCWD, "/proc/swaps", O_RDONLY, 0);
	long len;

	if (fd < 0)
		return 0;
	len = S3(SYS_read, fd, text, sizeof(text));
	(void)S1(SYS_close, fd);
	for (long i = 0; i + (long)wl <= len; i++)
	{
		if (rt_memeq(text + i, want, wl))
			return 1;
	}
	return 0;
}

/* A swap file of @pages pages at @path, every block written. */
static int swap_file_make(const char *path, char *page, unsigned int pages)
{
	long fd = S4(SYS_openat, AT_FDCWD, path, O_CREAT | O_RDWR, 0600);
	unsigned int i;

	if (fd < 0)
		return CONF_FAIL;
	for (i = 1; i <= pages; i++)
	{
		if (S4(SYS_pwrite64, fd, page, PG, i * PG) != PG)
			return CONF_FAIL;
	}
	if (swap_make(fd, page, pages) != CONF_PASS || S1(SYS_fsync, fd) != 0)
		return CONF_FAIL;
	return S1(SYS_close, fd) == 0 ? CONF_PASS : CONF_FAIL;
}

/*
 * Linux least_priority: areas turned on without SWAP_FLAG_PREFER get -2,
 * -3, ...; turning one off moves those below it up one.
 */
int mm_swap_default_priority(void)
{
	long page;

	if (!conf_guest)
		return CONF_TCONF;
	OK(page, map_anon(1, PROT_READ | PROT_WRITE));
	(void)S5(SYS_mount, "proc", "/proc", "proc", 0, 0);
	EXPECT(swap_file_make("/swap-p1", (char *)page, 16), CONF_PASS);
	EXPECT(swap_file_make("/swap-p2", (char *)page, 16), CONF_PASS);
	EXPECT(S2(SYS_swapon, "/swap-p1", 0), 0);
	EXPECT(S2(SYS_swapon, "/swap-p2", 0), 0);
	CHECK(swaps_has("\t-2\n") && swaps_has("\t-3\n"));
	EXPECT(S1(SYS_swapoff, "/swap-p1"), 0);
	CHECK(swaps_has("\t-2\n") && !swaps_has("\t-3\n"));
	EXPECT(S1(SYS_swapoff, "/swap-p2"), 0);
	EXPECT(S3(SYS_unlinkat, AT_FDCWD, "/swap-p1", 0), 0);
	EXPECT(S3(SYS_unlinkat, AT_FDCWD, "/swap-p2", 0), 0);
	EXPECT(S2(SYS_munmap, page, PG), 0);
	return CONF_PASS;
}

/* The same on a file of the root filesystem; one with holes is no area. */
int mm_swap_file(void)
{
	/* Pages that are in pieces on the disk are left out: some to spare. */
	const int pages = SWAP_PAGES + 8;
	struct stat st;
	long page;
	long fd;
	int result;
	int i;

	if (!conf_guest)
		return CONF_TCONF;
	OK(page, map_anon(1, PROT_READ | PROT_WRITE));
	/* Nor is a file of a filesystem without blocks. */
	(void)S5(SYS_mount, "proc", "/proc", "proc", 0, 0);
	EXPECT_ERR(S2(SYS_swapon, "/proc/version", 0), EINVAL);
	OK(fd, S4(SYS_openat, AT_FDCWD, "/swap-holes", O_CREAT | O_RDWR, 0600));
	EXPECT(swap_make(fd, (char *)page, pages), CONF_PASS);
	EXPECT(S2(SYS_ftruncate, fd, (pages + 1) * PG), 0);
	EXPECT(S2(SYS_fstat, fd, &st), 0);
	EXPECT(S1(SYS_close, fd), 0);
	/* MINIX fills what ftruncate(2) adds. */
	if (st.st_blocks * 512 < st.st_size)
		EXPECT_ERR(S2(SYS_swapon, "/swap-holes", 0), EINVAL);
	EXPECT(S3(SYS_unlinkat, AT_FDCWD, "/swap-holes", 0), 0);

	OK(fd, S4(SYS_openat, AT_FDCWD, "/swap-area", O_CREAT | O_RDWR, 0600));
	for (i = 1; i <= pages; i++)
		EXPECT(S4(SYS_pwrite64, fd, page, PG, i * PG), PG);
	EXPECT(swap_make(fd, (char *)page, pages), CONF_PASS);
	EXPECT(S1(SYS_fsync, fd), 0);
	EXPECT(S1(SYS_close, fd), 0);
	EXPECT(S2(SYS_swapon, "/swap-area", 0), 0);
	result = swap_paging_out("/swap-area");
	S1(SYS_swapoff, "/swap-area");
	EXPECT(S3(SYS_unlinkat, AT_FDCWD, "/swap-area", 0), 0);
	EXPECT(S2(SYS_munmap, page, PG), 0);
	return result;
}

/* Write to @fd for ever: *@on said it is a swap area, so that is refused. */
static void swap_file_writer(long fd, const char *page, const volatile int *on)
{
	for (;;)
	{
		int seen = *on;
		long ret = S4(SYS_pwrite64, fd, page, PG, 3 * PG);

		if (seen && *on == seen && ret != -ETXTBSY)
			rt_exit(90);
		if (ret != PG && ret != -ETXTBSY)
			rt_exit(91);
	}
}

/*
 * An active swap file is a file, not a name: no other name, open file or
 * truncate(2) changes it, one swapon(2) races no write, and its directory may
 * be renamed before swapoff(2).
 */
int mm_swap_file_is_kept(void)
{
	volatile int *on;
	long page;
	long map;
	long ro;
	long fd;
	long pid;
	int status;
	int i;

	if (!conf_guest)
		return CONF_TCONF;
	OK(page, map_anon(1, PROT_READ | PROT_WRITE));
	on = (volatile int *)S6(SYS_mmap, 0, PG, PROT_READ | PROT_WRITE,
				MAP_SHARED | MAP_ANONYMOUS, -1, 0);
	CHECK((long)on > 0);
	EXPECT(S3(SYS_mkdirat, AT_FDCWD, "/swap-d", 0755), 0);
	EXPECT(swap_file_make("/swap-d/a", (char *)page, 16), CONF_PASS);
	rt_fill((void *)page, 0, PG);
	EXPECT(S5(SYS_linkat, AT_FDCWD, "/swap-d/a", AT_FDCWD, "/swap-b", 0), 0);
	OK(fd, S4(SYS_openat, AT_FDCWD, "/swap-b", O_RDWR, 0));
	/* A mapping from before, with a page that was stored to. */
	OK(map, S6(SYS_mmap, 0, PG, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 2 * PG));
	*(volatile char *)map = 1;

	EXPECT(S2(SYS_swapon, "/swap-d/a", 0), 0);
	EXPECT_ERR(S6(SYS_mmap, 0, PG, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0), ETXTBSY);
	OK(ro, S6(SYS_mmap, 0, PG, PROT_READ, MAP_SHARED, fd, 2 * PG));
	EXPECT(*(volatile char *)ro, 1);
	EXPECT(S2(SYS_munmap, ro, PG), 0);
	OK(ro, S6(SYS_mmap, 0, PG, PROT_READ | PROT_WRITE, MAP_PRIVATE, fd, 2 * PG));
	*(volatile char *)ro = 2;
	EXPECT(S2(SYS_munmap, ro, PG), 0);
	OK(pid, rt_fork());
	if (pid == 0)
	{
		*(volatile char *)map = 3;
		rt_exit(0);
	}
	EXPECT(S4(SYS_wait4, pid, &status, 0, 0), pid);
	EXPECT(status & 0x7f, SIGBUS);
	EXPECT_ERR(S3(SYS_unlinkat, AT_FDCWD, "/swap-b", 0), EPERM);
	EXPECT_ERR(S4(SYS_renameat, AT_FDCWD, "/swap-b", AT_FDCWD, "/swap-c"), EPERM);
	EXPECT_ERR(S2(SYS_swapon, "/swap-b", 0), EBUSY);
	EXPECT_ERR(S4(SYS_pwrite64, fd, page, PG, PG), ETXTBSY);
	EXPECT_ERR(S2(SYS_ftruncate, fd, PG), ETXTBSY);
	EXPECT_ERR(S4(SYS_fallocate, fd, 0, 0, PG), ETXTBSY);
	EXPECT_ERR(S2(SYS_truncate, "/swap-d/a", PG), ETXTBSY);
	EXPECT_ERR(S2(SYS_truncate, "/swap-b", PG), ETXTBSY);
	EXPECT(S4(SYS_renameat, AT_FDCWD, "/swap-d", AT_FDCWD, "/swap-e"), 0);
	EXPECT(S1(SYS_swapoff, "/swap-e/a"), 0);
	*(volatile char *)map = 4;
	EXPECT(S2(SYS_munmap, map, PG), 0);
	EXPECT(S4(SYS_pwrite64, fd, page, PG, PG), PG);

	OK(pid, rt_fork());
	if (pid == 0)
		swap_file_writer(fd, (const char *)page, on);
	for (i = 1; i <= 200; i++)
	{
		EXPECT(S2(SYS_swapon, "/swap-e/a", 0), 0);
		*on = i;
		(void)S0(SYS_sched_yield);
		*on = 0;
		EXPECT(S1(SYS_swapoff, "/swap-b"), 0);
	}
	EXPECT(S4(SYS_wait4, pid, &status, 1 /* WNOHANG */, 0), 0);
	EXPECT(S2(SYS_kill, pid, SIGKILL), 0);
	EXPECT(S4(SYS_wait4, pid, &status, 0, 0), pid);

	EXPECT(S1(SYS_close, fd), 0);
	EXPECT(S3(SYS_unlinkat, AT_FDCWD, "/swap-b", 0), 0);
	EXPECT(S3(SYS_unlinkat, AT_FDCWD, "/swap-e/a", 0), 0);
	EXPECT(S3(SYS_unlinkat, AT_FDCWD, "/swap-e", AT_REMOVEDIR), 0);
	EXPECT(S2(SYS_munmap, on, PG), 0);
	EXPECT(S2(SYS_munmap, page, PG), 0);
	return CONF_PASS;
}

/* A task with KILLED_PAGES pages in swap, which says so by @ready. */
static void swapped_task(long ready)
{
	long a = map_anon(KILLED_PAGES, PROT_READ | PROT_WRITE);
	char c = 1;
	long i;

	if (a < 0)
		rt_exit(1);
	for (i = 0; i < KILLED_PAGES; i++)
		*(volatile char *)(a + i * PG) = 1;
	if (S3(SYS_madvise, a, KILLED_PAGES * PG, MADV_PAGEOUT) != 0 ||
	    S3(SYS_write, ready, &c, 1) != 1)
		rt_exit(2);
	for (;;)
		rt_sleep_ms(1000);
}

/*
 * swapoff(2) waits for the tasks that are on their way out: their memory is
 * of no task any more, but still has pages in swap.
 */
int mm_swapoff_after_kill(void)
{
	long pids[KILLED_TASKS];
	const char *area = NULL;
	long busy = 0;
	long page;
	long fd;
	long rc;
	int round;
	int fds[2];
	int i;
	char c;

	if (!conf_guest)
		return CONF_TCONF;
	OK(page, map_anon(1, PROT_READ | PROT_WRITE));
	fd = pressure_disk(&area, (unsigned char *)page);
	if (fd < 0)
		return CONF_TCONF;
	EXPECT(swap_make(fd, (char *)page, 2 * KILLED_TASKS * KILLED_PAGES), CONF_PASS);
	EXPECT(S1(SYS_fsync, fd), 0);
	EXPECT(S2(SYS_pipe2, fds, 0), 0);
	for (round = 0; round < KILLED_ROUNDS; round++)
	{
		EXPECT(S2(SYS_swapon, area, 0), 0);
		for (i = 0; i < KILLED_TASKS; i++)
		{
			pids[i] = rt_fork();
			if (pids[i] == 0)
				swapped_task(fds[1]);
		}
		for (i = 0; i < KILLED_TASKS; i++)
			EXPECT(S3(SYS_read, fds[0], &c, 1), 1);
		for (i = 0; i < KILLED_TASKS; i++)
			S2(SYS_kill, pids[i], SIGKILL);
		rc = S1(SYS_swapoff, area);
		busy += rc != 0;
		for (i = 0; i < KILLED_TASKS; i++)
			EXPECT(conf_child_status(pids[i], NULL, WAIT_MS), pids[i]);
		/* The next round needs it off. */
		for (i = 0; rc != 0 && i < 100; i++)
		{
			rt_sleep_ms(10);
			rc = S1(SYS_swapoff, area);
		}
		EXPECT(rc, 0);
	}
	S1(SYS_close, fds[0]);
	S1(SYS_close, fds[1]);
	rt_fill((void *)page, 0, PG);
	EXPECT(S4(SYS_pwrite64, fd, page, PG, 0), PG);
	EXPECT(S1(SYS_fsync, fd), 0);
	EXPECT(S1(SYS_close, fd), 0);
	/* How many of KILLED_ROUNDS. */
	EXPECT(busy, 0);
	return CONF_PASS;
}

static volatile int swapoff_alarms;

static void on_swapoff_alarm(int sig)
{
	(void)sig;
	swapoff_alarms++;
}

/*
 * A signal ends swapoff(2) while it brings pages back: EINTR, and the area is
 * used as before; with SA_RESTART the call goes on to its end.
 */
int mm_swapoff_signal(void)
{
	const struct itimerval soon = { .it_value = { .tv_usec = SIGNALLED_US } };
	const char *area = NULL;
	volatile unsigned char *p;
	long before;
	long page;
	long a;
	long fd;
	long i;

	if (!conf_guest)
		return CONF_TCONF;
	OK(page, map_anon(1, PROT_READ | PROT_WRITE));
	fd = pressure_disk(&area, (unsigned char *)page);
	if (fd < 0)
		return CONF_TCONF;
	EXPECT(swap_make(fd, (char *)page, 2 * SIGNALLED_PAGES), CONF_PASS);
	EXPECT(S1(SYS_fsync, fd), 0);
	OK(a, map_anon(SIGNALLED_PAGES, PROT_READ | PROT_WRITE));
	p = (volatile unsigned char *)a;
	for (i = 0; i < SIGNALLED_PAGES; i++)
		p[i * PG] = (unsigned char)(i % 251 + 1);
	EXPECT(S2(SYS_swapon, area, 0), 0);
	EXPECT(S3(SYS_madvise, a, SIGNALLED_PAGES * PG, MADV_PAGEOUT), 0);

	EXPECT(rt_sigaction(SIGALRM, on_swapoff_alarm, 0, 0), 0);
	EXPECT(S3(SYS_setitimer, ITIMER_REAL, &soon, 0), 0);
	EXPECT_ERR(S1(SYS_swapoff, area), EINTR);
	EXPECT(swapoff_alarms, 1);
	CHECK(swaps_has(area));
	/*
	 * What came back can go out to it again. The signal may have been there
	 * before the first page: this brings some.
	 */
	for (i = 0; i < SIGNALLED_PAGES / 2; i++)
		p[i * PG] = (unsigned char)(i % 251 + 1);
	before = swap_free_kb();
	EXPECT(S3(SYS_madvise, a, SIGNALLED_PAGES * PG, MADV_PAGEOUT), 0);
	CHECK(swap_free_kb() < before);

	EXPECT(rt_sigaction(SIGALRM, on_swapoff_alarm, SA_RESTART, 0), 0);
	EXPECT(S3(SYS_setitimer, ITIMER_REAL, &soon, 0), 0);
	EXPECT(S1(SYS_swapoff, area), 0);
	EXPECT(swapoff_alarms, 2);
	CHECK(!swaps_has(area));
	for (i = 0; i < SIGNALLED_PAGES; i++)
		CHECK(p[i * PG] == (unsigned char)(i % 251 + 1));

	EXPECT(S2(SYS_munmap, a, SIGNALLED_PAGES * PG), 0);
	rt_fill((void *)page, 0, PG);
	EXPECT(S4(SYS_pwrite64, fd, page, PG, 0), PG);
	EXPECT(S1(SYS_fsync, fd), 0);
	return S1(SYS_close, fd) == 0 ? CONF_PASS : CONF_FAIL;
}
