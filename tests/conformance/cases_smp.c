/* SPDX-License-Identifier: GPL-3.0-only */
/*
 * IR0 Kernel — Core system software
 * Copyright (C) 2026  Iván Rodriguez
 *
 * File: cases_smp.c
 * Description: Linux ABI conformance cases on several CPUs: affinity, user
 *              code running at the same time, and changes one CPU makes to
 *              an address space another one is using. TCONF on one CPU.
 */

#include "conf.h"

#include <dirent.h>
#include <elf.h>
#include <sys/file.h>
#include <sys/ioctl.h>
#include <sys/ipc.h>
#include <sys/mman.h>
#include <sys/prctl.h>
#include <sys/resource.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/statfs.h>
#include <sys/un.h>
#include <netinet/in.h>
#include <stddef.h>
#include <string.h>
#include <termios.h>

#define MS_RDONLY 1
#define MS_REMOUNT 32
#define WAIT_MS 20000L
#define PG 4096L
/* Linux uapi/linux/sched.h: VM, FS, FILES, SIGHAND, THREAD. */
#define THREAD_FLAGS 0x00010f00UL
/* Linux uapi/linux/futex.h */
#define FUTEX_WAIT 0
#define FUTEX_WAKE 1

#define STORM_FD 60
#define PIPE_TURNS 2000
#define WRITEV_RECORDS 2000
#define PIPE_STREAM (2 * 1024 * 1024)
#define GROUP_SIGNAL 40
#define STOP_ROUNDS 2000
#define NAME_ROUNDS 15
#define CRED_UID 1000
#define CRED_MS 3000
#define CRED_PIPES 20
#define CORE_LIMIT 65536UL
#define CORE_ROUNDS 6
/* struct elf_prstatus: pr_pid and pr_reg, and the stack pointer in it. */
#define PRSTATUS_PID 32
#define PRSTATUS_REG 112
#if defined(__x86_64__)
#define PRREG_SP 19
#else
#define PRREG_SP 31
#endif
#define CORE_THREADS 3
#define CORE_NOTES 65536
#define HOG_WORKERS 4
#define HOG_BYTES (1UL << 30)
#define LOCK_ROUNDS 10
#define LOCK_BLOCKS_MS 20
#define RECORD 5000
#define RECORD_ROUNDS 15 /* each worker: 300 KB fit the test disk */

static unsigned long online_mask(void)
{
	unsigned long mask[16] = { 0 };

	if (S3(SYS_sched_getaffinity, 0, sizeof(mask), mask) < 0)
		return 1;
	return mask[0];
}

static long pin(int cpu)
{
	unsigned long mask = 1UL << cpu;

	return S3(SYS_sched_setaffinity, 0, sizeof(mask), &mask);
}

static long on_cpu(void)
{
	unsigned int cpu = 99;

	return S3(SYS_getcpu, &cpu, 0, 0) < 0 ? -1 : (long)cpu;
}

/* Two CPUs this process may use, or 0. */
static int two_cpus(int *a, int *b)
{
	unsigned long mask = online_mask();
	int cpu;

	*a = *b = -1;
	for (cpu = 0; cpu < 64; cpu++)
	{
		if (!(mask >> cpu & 1))
			continue;
		if (*a < 0)
			*a = cpu;
		else if (*b < 0)
			*b = cpu;
	}
	return *b >= 0;
}

static void *shared_page(void)
{
	long p = S6(SYS_mmap, 0, PG, PROT_READ | PROT_WRITE,
		    MAP_SHARED | MAP_ANONYMOUS | MAP_POPULATE, -1, 0);

	return p < 0 && p > -4096 ? 0 : (void *)p;
}

/* sched_setaffinity(2) has moved the caller by the time it returns. */
int smp_affinity_moves(void)
{
	unsigned long mask = online_mask();
	int status = 0;
	long pid;
	int round;
	int cpu;

	OK(pid, rt_fork());
	if (pid == 0)
	{
		for (round = 0; round < 50; round++)
		{
			for (cpu = 0; cpu < 64; cpu++)
			{
				if (!(mask >> cpu & 1))
					continue;
				if (pin(cpu) != 0)
					rt_exit(2);
				if (on_cpu() != cpu)
					rt_exit(3);
			}
		}
		rt_exit(0);
	}
	EXPECT(conf_child_status(pid, &status, WAIT_MS), pid);
	EXPECT(status, 0);
	return CONF_PASS;
}

/* Wait in user mode, with no system call, until *@word is @want. */
static int spin_until(volatile int *word, int want, long limit_ms)
{
	long start = rt_now_ms();
	long n;

	for (n = 1; __atomic_load_n(word, __ATOMIC_ACQUIRE) != want; n++)
	{
		if (n % 5000000 == 0 && rt_now_ms() - start > limit_ms)
			return -1;
	}
	return 0;
}

/*
 * Two processes hand a word to each other in shared memory and never enter
 * the kernel for it. On two CPUs a turn takes nanoseconds; sharing one, every
 * turn waits for the other's quantum to end, 20 s or more in all.
 */
#define SPIN_TURNS 10000
#define SPIN_MAX_MS 3000

int smp_user_code_in_parallel(void)
{
	volatile int *word = shared_page();
	int status = 0;
	long start;
	long took;
	long pid;
	int a;
	int b;
	int i;

	if (!two_cpus(&a, &b))
		return CONF_TCONF;
	CHECK(word != 0);
	*word = 0;
	OK(pid, rt_fork());
	if (pid == 0)
	{
		if (pin(b) != 0)
			rt_exit(2);
		for (i = 0; i < SPIN_TURNS; i++)
		{
			if (spin_until(word, 2 * i + 1, WAIT_MS) != 0)
				rt_exit(3);
			__atomic_store_n(word, 2 * i + 2, __ATOMIC_RELEASE);
		}
		rt_exit(0);
	}
	EXPECT(pin(a), 0);
	start = rt_now_ms();
	for (i = 0; i < SPIN_TURNS; i++)
	{
		__atomic_store_n(word, 2 * i + 1, __ATOMIC_RELEASE);
		if (spin_until(word, 2 * i + 2, WAIT_MS) != 0)
			break;
	}
	took = rt_now_ms() - start;
	rt_diag("turns", i);
	rt_diag("ms", took);
	EXPECT(conf_child_status(pid, &status, WAIT_MS), pid);
	EXPECT(status, 0);
	EXPECT(i, SPIN_TURNS);
	CHECK(took < SPIN_MAX_MS);
	return CONF_PASS;
}

/* A page one thread uses without pause while the other takes it away. */
struct taken_page
{
	volatile char *page;
	volatile int using_it;
	volatile int taken;
	int write;
	int cpu;
};

static int page_user(void *arg)
{
	struct taken_page *t = arg;

	if (pin(t->cpu) != 0)
		S1(SYS_exit_group, 2);
	while (!__atomic_load_n(&t->taken, __ATOMIC_ACQUIRE))
	{
		if (t->write)
			t->page[0]++;
		else
			(void)t->page[0];
		t->using_it = 1;
	}
	/* The other CPU is done: one more access must fault. */
	if (t->write)
		t->page[0]++;
	else
		(void)t->page[0];
	S1(SYS_exit_group, 5);
	return 0;
}

static int page_taken_away(int write)
{
	static char stack[16384] __attribute__((aligned(16)));
	static struct taken_page t;
	int status = 0;
	long pid;
	long r;
	int a;
	int b;

	if (!two_cpus(&a, &b))
		return CONF_TCONF;
	OK(pid, rt_fork());
	if (pid == 0)
	{
		r = S6(SYS_mmap, 0, PG, PROT_READ | PROT_WRITE,
		       MAP_PRIVATE | MAP_ANONYMOUS | MAP_POPULATE, -1, 0);
		t.page = (volatile char *)r;
		t.write = write;
		t.cpu = b;
		if (pin(a) != 0 ||
		    rt_clone_fn(THREAD_FLAGS, stack + sizeof(stack), page_user,
				&t) < 0)
			rt_exit(3);
		if (spin_until(&t.using_it, 1, WAIT_MS) != 0)
			rt_exit(4);
		r = write ? S3(SYS_mprotect, t.page, PG, PROT_READ)
			  : S2(SYS_munmap, t.page, PG);
		if (r != 0)
			rt_exit(6);
		__atomic_store_n(&t.taken, 1, __ATOMIC_RELEASE);
		rt_sleep_ms(WAIT_MS / 2);
		rt_exit(7);
	}
	EXPECT(conf_child_status(pid, &status, WAIT_MS), pid);
	EXPECT(status & 0x7f, SIGSEGV);
	return CONF_PASS;
}

/* After munmap(2) returns, no CPU reads the page any more. */
int smp_munmap_seen_by_other_cpu(void)
{
	return page_taken_away(0);
}

/* After mprotect(PROT_READ) returns, no CPU writes the page any more. */
int smp_mprotect_seen_by_other_cpu(void)
{
	return page_taken_away(1);
}

/*
 * Threads on every CPU add to the same words the moment their pages are
 * mapped (even rounds, the first touch) or are copy-on-write after a fork
 * (odd rounds). The faults on one page race: a kernel that maps two frames
 * for it, one after the other, loses the additions made to the first.
 */
#define TOUCH_WORKERS 4
#define TOUCH_PAGES 64
#define TOUCH_ROUNDS 60

struct touch
{
	volatile int round;	/* the round the workers may run */
	volatile int done;	/* workers that finished it */
	volatile int next_worker;
	unsigned long mask;
	volatile char *pages;
};

static int touch_worker(void *arg)
{
	struct touch *t = arg;
	int worker = __atomic_fetch_add(&t->next_worker, 1, __ATOMIC_ACQ_REL);
	int cpu = -1;
	int round;
	int i;

	for (i = 0; i <= worker; i++)
	{
		do
			cpu = (cpu + 1) % 64;
		while (!(t->mask >> cpu & 1UL));
	}
	if (pin(cpu) != 0)
		rt_exit(10);
	for (round = 1; round <= TOUCH_ROUNDS; round++)
	{
		if (spin_until(&t->round, round, WAIT_MS) != 0)
			rt_exit(11);
		for (i = 0; i < TOUCH_PAGES; i++)
			__atomic_fetch_add((volatile int *)(t->pages + i * PG),
					   1, __ATOMIC_RELAXED);
		__atomic_fetch_add(&t->done, 1, __ATOMIC_ACQ_REL);
	}
	for (;;)
		rt_sleep_ms(1000);
}

static int touch_run(unsigned long mask)
{
	static char stacks[TOUCH_WORKERS][16384] __attribute__((aligned(16)));
	struct touch t = { .mask = mask };
	long pid = -1;
	int status;
	int round;
	int i;

	for (i = 0; i < TOUCH_WORKERS; i++)
	{
		if (rt_clone_fn(THREAD_FLAGS, stacks[i] + sizeof(stacks[i]),
				touch_worker, &t) < 0)
			return 2;
	}
	for (round = 1; round <= TOUCH_ROUNDS; round++)
	{
		long r = S6(SYS_mmap, 0, TOUCH_PAGES * PG, PROT_READ | PROT_WRITE,
			    MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);

		if (r < 0 && r > -4096)
			return 3;
		t.pages = (volatile char *)r;
		if (round & 1)
		{
			for (i = 0; i < TOUCH_PAGES; i++)
				*(volatile int *)(t.pages + i * PG) = 0;
			pid = rt_fork();
			if (pid == 0)
				rt_exit(0);
			if (pid < 0)
				return 4;
		}
		t.done = 0;
		__atomic_store_n(&t.round, round, __ATOMIC_RELEASE);
		if (spin_until(&t.done, TOUCH_WORKERS, WAIT_MS) != 0)
			return 5;
		for (i = 0; i < TOUCH_PAGES; i++)
		{
			if (*(volatile int *)(t.pages + i * PG) != TOUCH_WORKERS)
				return 6 + (round & 1);
		}
		if (S2(SYS_munmap, r, TOUCH_PAGES * PG) != 0)
			return 8;
		if ((round & 1) && conf_child_status(pid, &status, WAIT_MS) != pid)
			return 9;
	}
	return 0;
}

int smp_first_touch_race(void)
{
	int status = 0;
	long pid;
	int a;
	int b;

	if (!two_cpus(&a, &b))
		return CONF_TCONF;
	OK(pid, rt_fork());
	if (pid == 0)
		rt_exit(touch_run(online_mask()));
	EXPECT(conf_child_status(pid, &status, WAIT_MS), pid);
	EXPECT(status, 0);
	return CONF_PASS;
}

/*
 * Faults of one program run together: while three threads add to the first
 * word of each copy-on-write page, a fourth has read(2) write the next word
 * of the same pages. No addition and no read is lost to another's copy.
 */
#define COPY_ADDERS 3
#define COPY_PAGES 32
#define COPY_ROUNDS 40
#define COPY_MAGIC 0x5eed0000

struct cow_copy
{
	volatile int round;
	volatile int done;
	volatile int next_worker;
	unsigned long mask;
	volatile char *pages;
	int pipe[2];
};

static int cow_copy_worker(void *arg)
{
	struct cow_copy *c = arg;
	int worker = __atomic_fetch_add(&c->next_worker, 1, __ATOMIC_ACQ_REL);
	int cpu = -1;
	int round;
	int i;

	for (i = 0; i <= worker; i++)
	{
		do
			cpu = (cpu + 1) % 64;
		while (!(c->mask >> cpu & 1UL));
	}
	if (pin(cpu) != 0)
		rt_exit(10);
	for (round = 1; round <= COPY_ROUNDS; round++)
	{
		if (spin_until(&c->round, round, WAIT_MS) != 0)
			rt_exit(11);
		for (i = 0; i < COPY_PAGES; i++)
		{
			volatile int *word = (volatile int *)(c->pages + i * PG);

			if (worker < COPY_ADDERS)
				__atomic_fetch_add(word, 1, __ATOMIC_RELAXED);
			else
			{
				int v = COPY_MAGIC + i;

				if (S3(SYS_write, c->pipe[1], &v, sizeof(v)) != sizeof(v) ||
				    S3(SYS_read, c->pipe[0], (long)(word + 1), sizeof(v)) != sizeof(v))
					rt_exit(12);
			}
		}
		__atomic_fetch_add(&c->done, 1, __ATOMIC_ACQ_REL);
	}
	for (;;)
		rt_sleep_ms(1000);
}

static int cow_copy_run(unsigned long mask)
{
	static char stacks[COPY_ADDERS + 1][16384] __attribute__((aligned(16)));
	struct cow_copy c = { .mask = mask };
	int status;
	int round;
	int i;

	if (S2(SYS_pipe2, (long)c.pipe, 0) != 0)
		return 2;
	for (i = 0; i <= COPY_ADDERS; i++)
	{
		if (rt_clone_fn(THREAD_FLAGS, stacks[i] + sizeof(stacks[i]), cow_copy_worker,
				&c) < 0)
			return 3;
	}
	for (round = 1; round <= COPY_ROUNDS; round++)
	{
		long r = S6(SYS_mmap, 0, COPY_PAGES * PG, PROT_READ | PROT_WRITE,
			    MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
		long pid;

		if (r < 0 && r > -4096)
			return 4;
		c.pages = (volatile char *)r;
		for (i = 0; i < COPY_PAGES; i++)
			((volatile int *)(c.pages + i * PG))[0] = 0;
		/* A child shares every page: each first write copies it. */
		pid = rt_fork();
		if (pid == 0)
			rt_exit(0);
		if (pid < 0)
			return 5;
		c.done = 0;
		__atomic_store_n(&c.round, round, __ATOMIC_RELEASE);
		if (spin_until(&c.done, COPY_ADDERS + 1, WAIT_MS) != 0)
			return 6;
		for (i = 0; i < COPY_PAGES; i++)
		{
			volatile int *word = (volatile int *)(c.pages + i * PG);

			if (word[0] != COPY_ADDERS)
				return 7;
			if (word[1] != COPY_MAGIC + i)
				return 8;
		}
		if (S2(SYS_munmap, r, COPY_PAGES * PG) != 0)
			return 9;
		if (conf_child_status(pid, &status, WAIT_MS) != pid)
			return 10;
	}
	return 0;
}

int smp_cow_copy_race(void)
{
	int status = 0;
	long pid;
	int a;
	int b;

	if (!two_cpus(&a, &b))
		return CONF_TCONF;
	OK(pid, rt_fork());
	if (pid == 0)
		rt_exit(cow_copy_run(online_mask()));
	EXPECT(conf_child_status(pid, &status, WAIT_MS), pid);
	EXPECT(status, 0);
	return CONF_PASS;
}

/*
 * Threads on every CPU map, write, protect, drop and unmap memory of their
 * own in one address space: no thread sees another's pages or loses its own.
 */
#define MAP_WORKERS 4
#define MAP_ROUNDS 150
#define MAP_PAGES 8

struct storm
{
	volatile int next_worker;
	volatile int done;
	unsigned long mask;
	/* 0, or the exit status that says what went wrong */
	int (*round)(int worker, int round);
};

static int map_round(int worker, int round)
{
	int tag = worker * MAP_ROUNDS + round + 1;
	volatile char *pages;
	long r;
	int i;

	r = S6(SYS_mmap, 0, MAP_PAGES * PG, PROT_READ | PROT_WRITE,
	       MAP_ANONYMOUS | (round & 1 ? MAP_PRIVATE : MAP_SHARED), -1, 0);
	if (r < 0 && r > -4096)
		return 20;
	pages = (volatile char *)r;
	for (i = 0; i < MAP_PAGES; i++)
	{
		if (*(volatile int *)(pages + i * PG) != 0)
			return 21;
		*(volatile int *)(pages + i * PG) = tag;
	}
	/* The middle page becomes a mapping of its own, and merges back. */
	if (S3(SYS_mprotect, pages + 3 * PG, PG, PROT_READ) != 0)
		return 22;
	for (i = 0; i < MAP_PAGES; i++)
	{
		if (*(volatile int *)(pages + i * PG) != tag)
			return 23;
	}
	if (S3(SYS_mprotect, pages + 3 * PG, PG, PROT_READ | PROT_WRITE) != 0)
		return 24;
	if (round & 1)
	{
		if (S3(SYS_madvise, pages, PG, MADV_DONTNEED) != 0)
			return 25;
		if (*(volatile int *)pages != 0)
			return 26;
	}
	/* A hole first, then the rest. */
	if (S2(SYS_munmap, pages + 2 * PG, PG) != 0)
		return 27;
	if (*(volatile int *)(pages + PG) != tag ||
	    *(volatile int *)(pages + 5 * PG) != tag)
		return 28;
	return S2(SYS_munmap, pages, MAP_PAGES * PG) == 0 ? 0 : 29;
}

static int storm_thread(void *arg)
{
	struct storm *m = arg;
	int worker = __atomic_fetch_add(&m->next_worker, 1, __ATOMIC_ACQ_REL);
	int cpu = -1;
	int round;
	int ret;
	int i;

	for (i = 0; i <= worker; i++)
	{
		do
			cpu = (cpu + 1) % 64;
		while (!(m->mask >> cpu & 1UL));
	}
	if (pin(cpu) != 0)
		rt_exit(10);
	for (round = 0; round < MAP_ROUNDS; round++)
	{
		ret = m->round(worker, round);
		if (ret != 0)
			rt_exit(ret);
	}
	__atomic_fetch_add(&m->done, 1, __ATOMIC_ACQ_REL);
	for (;;)
		rt_sleep_ms(1000);
}

/* @round in a thread on each CPU, MAP_ROUNDS times, in one process. */
static int storm_run(int (*round)(int worker, int round))
{
	static char stacks[MAP_WORKERS][16384] __attribute__((aligned(16)));
	struct storm m = { .mask = online_mask(), .round = round };
	int status = 0;
	long pid;
	int a;
	int b;
	int i;

	if (!two_cpus(&a, &b))
		return CONF_TCONF;
	OK(pid, rt_fork());
	if (pid == 0)
	{
		for (i = 0; i < MAP_WORKERS; i++)
		{
			if (rt_clone_fn(THREAD_FLAGS,
					stacks[i] + sizeof(stacks[i]),
					storm_thread, &m) < 0)
				rt_exit(2);
		}
		rt_exit(spin_until(&m.done, MAP_WORKERS, WAIT_MS) != 0 ? 3 : 0);
	}
	EXPECT(conf_child_status(pid, &status, WAIT_MS), pid);
	EXPECT(status, 0);
	return CONF_PASS;
}

int smp_mmap_storm(void)
{
	return storm_run(map_round);
}

/*
 * Threads on every CPU open, duplicate and close in one descriptor table.
 * Each pipe returns the bytes its thread wrote, so no descriptor was given
 * twice; and STORM_FD, which all of them replace, use and close, names a
 * live eventfd or nothing.
 */
static int fd_round(int worker, int round)
{
	int tag = worker * MAP_ROUNDS + round + 1;
	uint64_t v = 1;
	int got = 0;
	int p[2];
	long e;
	long d;
	long r;

	if (S2(SYS_pipe2, p, 0) != 0)
		return 20;
	d = S1(SYS_dup, p[0]);
	if (d < 0 || S1(SYS_close, p[0]) != 0)
		return 21;
	if (S3(SYS_write, p[1], &tag, sizeof(tag)) != sizeof(tag) ||
	    S3(SYS_read, d, &got, sizeof(got)) != sizeof(got) || got != tag)
		return 22;
	e = S2(SYS_eventfd2, 0, O_NONBLOCK);
	if (e < 0 || S3(SYS_dup3, e, STORM_FD, 0) != STORM_FD)
		return 23;
	r = S3(SYS_write, STORM_FD, &v, sizeof(v));
	if (r != sizeof(v) && r != -EBADF)
		return 24;
	r = S3(SYS_read, STORM_FD, &v, sizeof(v));
	if (r != sizeof(v) && r != -EBADF && r != -EAGAIN)
		return 25;
	r = S1(SYS_close, STORM_FD);
	if (r != 0 && r != -EBADF)
		return 26;
	if (S1(SYS_close, e) != 0 || S1(SYS_close, p[1]) != 0)
		return 27;
	/* The last writer is gone: end of file, not a wait. */
	if (S3(SYS_read, d, &got, sizeof(got)) != 0)
		return 28;
	return S1(SYS_close, d) == 0 ? 0 : 29;
}

int smp_fd_storm(void)
{
	return storm_run(fd_round);
}

/*
 * One table that doubles again and again under threads that use it: no
 * descriptor is lost, and none names another's file.
 */
static int fd_grow_round(int worker, int round)
{
	uint64_t v = (uint64_t)worker + 1;
	int high = 64 + round * round * MAP_WORKERS + worker;
	uint64_t got = 0;
	long e = S2(SYS_eventfd2, 0, O_NONBLOCK);
	int i;

	if (e < 0 || S3(SYS_dup3, e, high, 0) != high)
		return 30;
	for (i = 0; i < 20; i++)
	{
		if (S3(SYS_write, i & 1 ? e : high, &v, sizeof(v)) != sizeof(v) ||
		    S3(SYS_read, i & 1 ? high : e, &got, sizeof(got)) != sizeof(got) ||
		    got != v)
			return 31;
	}
	if (S1(SYS_close, e) != 0)
		return 32;
	return round % 3 || S1(SYS_close, high) == 0 ? 0 : 33;
}

int smp_fd_table_grows(void)
{
	struct rlimit rl = { 1048576, 1048576 };
	struct rlimit old;
	int ret;

	EXPECT(S4(SYS_prlimit64, 0, RLIMIT_NOFILE, &rl, &old), 0);
	ret = storm_run(fd_grow_round);
	EXPECT(S4(SYS_prlimit64, 0, RLIMIT_NOFILE, &old, 0), 0);
	return ret;
}

/*
 * A pipe between CPUs: a byte that goes back and forth loses no wakeup, and
 * a stream arrives whole and in order, then ends.
 */

static unsigned char stream_byte(long at)
{
	return (unsigned char)(at * 7 + (at >> 8));
}

static int pipe_peer(int in, int out)
{
	static unsigned char buf[5000];
	long at = 0;
	char c;
	long r;
	int i;

	for (i = 0; i < PIPE_TURNS; i++)
	{
		if (S3(SYS_read, in, &c, 1) != 1 || S3(SYS_write, out, &c, 1) != 1)
			return 3;
	}
	while (at < PIPE_STREAM)
	{
		long n = 1 + at % (long)sizeof(buf);

		if (n > PIPE_STREAM - at)
			n = PIPE_STREAM - at;
		for (i = 0; i < n; i++)
			buf[i] = stream_byte(at + i);
		r = S3(SYS_write, out, buf, n);
		if (r != n)
			return 4;
		at += r;
	}
	return 0;
}

int smp_pipe_between_cpus(void)
{
	static unsigned char buf[4096];
	int status = 0;
	int to[2];
	int from[2];
	long at = 0;
	long pid;
	long r;
	int a;
	int b;
	int i;

	if (!two_cpus(&a, &b))
		return CONF_TCONF;
	EXPECT(S2(SYS_pipe2, to, 0), 0);
	EXPECT(S2(SYS_pipe2, from, 0), 0);
	OK(pid, rt_fork());
	if (pid == 0)
	{
		S1(SYS_close, from[0]);
		rt_exit(pin(b) != 0 ? 2 : pipe_peer(to[0], from[1]));
	}
	EXPECT(S1(SYS_close, from[1]), 0);
	EXPECT(pin(a), 0);
	for (i = 0; i < PIPE_TURNS; i++)
	{
		char c = (char)i;
		char back = 0;

		CHECK(S3(SYS_write, to[1], &c, 1) == 1);
		CHECK(S3(SYS_read, from[0], &back, 1) == 1);
		CHECK(back == c);
	}
	while ((r = S3(SYS_read, from[0], buf, sizeof(buf))) > 0)
	{
		for (i = 0; i < r; i++)
			CHECK(buf[i] == stream_byte(at + i));
		at += r;
	}
	EXPECT(r, 0);
	EXPECT(at, PIPE_STREAM);
	EXPECT(conf_child_status(pid, &status, WAIT_MS), pid);
	EXPECT(status, 0);
	return CONF_PASS;
}

/* futex(2) between CPUs loses no wakeup. */
#define FUTEX_TURNS 2000

static int futex_turn(volatile int *word, int from, int to)
{
	while (__atomic_load_n(word, __ATOMIC_ACQUIRE) != from)
	{
		struct timespec ts = { .tv_sec = 5, .tv_nsec = 0 };
		long r = S6(SYS_futex, word, FUTEX_WAIT, to, &ts, 0, 0);

		if (r == -ETIMEDOUT)
			return -1;
	}
	__atomic_store_n(word, to, __ATOMIC_RELEASE);
	S6(SYS_futex, word, FUTEX_WAKE, 1, 0, 0, 0);
	return 0;
}

int smp_futex_between_cpus(void)
{
	volatile int *word = shared_page();
	int status = 0;
	long start;
	long pid;
	int a;
	int b;
	int i;

	if (!two_cpus(&a, &b))
		return CONF_TCONF;
	CHECK(word != 0);
	*word = 0;
	OK(pid, rt_fork());
	if (pid == 0)
	{
		if (pin(b) != 0)
			rt_exit(2);
		for (i = 0; i < FUTEX_TURNS; i++)
		{
			if (futex_turn(word, 1, 0) != 0)
				rt_exit(3);
		}
		rt_exit(0);
	}
	EXPECT(pin(a), 0);
	start = rt_now_ms();
	for (i = 0; i < FUTEX_TURNS; i++)
	{
		if (futex_turn(word, 0, 1) != 0)
			break;
	}
	rt_diag("ms", rt_now_ms() - start);
	EXPECT(conf_child_status(pid, &status, WAIT_MS), pid);
	EXPECT(status, 0);
	EXPECT(i, FUTEX_TURNS);
	return CONF_PASS;
}

/*
 * kill(2) from one CPU against a task that blocks and unblocks the signal and
 * sleeps on another: every round's signal runs its handler.
 */
#define KILL_ROUNDS 500

static volatile int kill_handled;

static void on_round_signal(int sig)
{
	(void)sig;
	kill_handled++;
}

static int kill_target(volatile int *word)
{
	unsigned long set = 1UL << (SIGUSR1 - 1);
	int round;

	if (rt_sigaction(SIGUSR1, on_round_signal, 0, 0) != 0)
		return 3;
	for (round = 1; round <= KILL_ROUNDS; round++)
	{
		long start = rt_now_ms();

		if (S4(SYS_rt_sigprocmask, SIG_BLOCK, &set, 0, 8) != 0)
			return 4;
		__atomic_store_n(word, round, __ATOMIC_RELEASE);
		if (S4(SYS_rt_sigprocmask, SIG_UNBLOCK, &set, 0, 8) != 0)
			return 5;
		while (kill_handled < round)
		{
			if (rt_now_ms() - start > WAIT_MS / 2)
				return 6;
			rt_sleep_ms(5);
		}
		if (kill_handled != round)
			return 7;
	}
	return 0;
}

int smp_kill_between_cpus(void)
{
	volatile int *word = shared_page();
	int status = 0;
	int round;
	long pid;
	int a;
	int b;

	if (!two_cpus(&a, &b))
		return CONF_TCONF;
	CHECK(word != 0);
	*word = 0;
	OK(pid, rt_fork());
	if (pid == 0)
		rt_exit(pin(b) != 0 ? 2 : kill_target(word));
	EXPECT(pin(a), 0);
	for (round = 1; round <= KILL_ROUNDS; round++)
	{
		if (spin_until(word, round, WAIT_MS) != 0)
			break;
		if (S2(SYS_kill, pid, SIGUSR1) != 0)
			break;
	}
	EXPECT(conf_child_status(pid, &status, WAIT_MS), pid);
	EXPECT(status, 0);
	EXPECT(round, KILL_ROUNDS + 1);
	return CONF_PASS;
}

/*
 * Every thread sends real-time signals to its process. Each one is queued
 * and runs one handler, in whichever thread takes it.
 */
static volatile int g_group_sent;
static volatile int g_group_taken;

static void on_group_signal(int sig)
{
	(void)sig;
	__atomic_fetch_add(&g_group_taken, 1, __ATOMIC_ACQ_REL);
}

static int group_signal_round(int worker, int round)
{
	int taken;

	(void)worker;
	(void)round;
	__atomic_fetch_add(&g_group_sent, 1, __ATOMIC_ACQ_REL);
	if (S2(SYS_kill, S0(SYS_getpid), GROUP_SIGNAL) != 0)
		return 50;
	taken = __atomic_load_n(&g_group_taken, __ATOMIC_ACQUIRE);
	return taken > __atomic_load_n(&g_group_sent, __ATOMIC_ACQUIRE) ? 51 : 0;
}

int smp_group_signal_taken_once(void)
{
	long r;

	OK(r, rt_sigaction(GROUP_SIGNAL, on_group_signal, SA_RESTART, 0));
	return storm_run(group_signal_round);
}

/* The counter at @word moves on by two: one step may be in flight. */
static int moves_on(volatile int *word, long limit_ms)
{
	int seen = __atomic_load_n(word, __ATOMIC_ACQUIRE);
	long start = rt_now_ms();
	long n;

	for (n = 1; __atomic_load_n(word, __ATOMIC_ACQUIRE) - seen < 2; n++)
	{
		if (n % 1000000 == 0 && rt_now_ms() - start > limit_ms)
			return 0;
	}
	return 1;
}

/* What /proc says of @pid: its state and the call it is in, for the log. */
static void show_task(long pid, const char *file)
{
	char path[64] = "/proc/";
	char buf[160];
	long fd;
	long n;

	rt_catn(path, sizeof(path), pid);
	rt_cat(path, sizeof(path), file);
	fd = S4(SYS_openat, AT_FDCWD, path, O_RDONLY | O_CLOEXEC, 0);
	if (fd < 0)
		return;
	n = S3(SYS_read, fd, buf, sizeof(buf) - 1);
	S1(SYS_close, fd);
	if (n <= 0)
		return;
	buf[n] = '\0';
	rt_puts("# ");
	rt_puts(path);
	rt_puts(": ");
	rt_puts(buf);
	if (buf[n - 1] != '\n')
		rt_puts("\n");
}

/* A SIGCONT sent right after a SIGSTOP always leaves the process running. */
int smp_stop_then_cont(void)
{
	volatile int *word = shared_page();
	int status = 0;
	int round;
	long pid;
	int a;
	int b;

	if (!two_cpus(&a, &b))
		return CONF_TCONF;
	CHECK(word != 0);
	*word = 0;
	OK(pid, rt_fork());
	if (pid == 0)
	{
		if (pin(b) != 0)
			rt_exit(2);
		for (;;)
		{
			S0(SYS_getppid);
			__atomic_fetch_add(word, 1, __ATOMIC_ACQ_REL);
		}
	}
	EXPECT(pin(a), 0);
	for (round = 0; round < STOP_ROUNDS; round++)
	{
		if (S2(SYS_kill, pid, SIGSTOP) != 0 ||
		    S2(SYS_kill, pid, SIGCONT) != 0)
			break;
		if (!moves_on(word, 2000))
		{
			show_task(pid, "/stat");
			show_task(pid, "/syscall");
			break;
		}
	}
	EXPECT(S2(SYS_kill, pid, SIGKILL), 0);
	EXPECT(conf_child_status(pid, &status, WAIT_MS), pid);
	EXPECT(round, STOP_ROUNDS);
	return CONF_PASS;
}

/*
 * Threads write records of more than a page to one open file. Each write(2)
 * goes where the last one ended and no other lands inside it: with O_APPEND
 * (inode lock) and without (the position of the shared open file).
 */
static long g_record_fd;

static int record_round(int worker, int round)
{
	char rec[RECORD];
	int i;

	if (round >= RECORD_ROUNDS)
		return 0;
	for (i = 0; i < RECORD; i++)
		rec[i] = (char)('a' + worker);
	return S3(SYS_write, g_record_fd, rec, RECORD) == RECORD ? 0 : 52;
}

static int records_whole(int flags)
{
	char rec[RECORD];
	int ret;
	int n;
	int i;

	OK(g_record_fd, S4(SYS_openat, AT_FDCWD, "records",
			   O_CREAT | O_RDWR | flags, 0644));
	ret = storm_run(record_round);
	if (ret != CONF_PASS)
		return ret;
	EXPECT(S3(SYS_lseek, g_record_fd, 0, SEEK_END),
	       (long)MAP_WORKERS * RECORD_ROUNDS * RECORD);
	for (n = 0; n < MAP_WORKERS * RECORD_ROUNDS; n++)
	{
		EXPECT(S4(SYS_pread64, g_record_fd, rec, RECORD,
			  (long)n * RECORD), RECORD);
		for (i = 1; i < RECORD; i++)
		{
			if (rec[i] != rec[0])
				break;
		}
		EXPECT(i, RECORD);
	}
	return CONF_PASS;
}

int smp_append_whole_records(void)
{
	return records_whole(O_APPEND);
}

int smp_shared_position(void)
{
	return records_whole(0);
}

/* O_CREAT | O_EXCL from every CPU: one of them makes each name. */
static volatile int *g_made;

static int excl_round(int worker, int round)
{
	char name[] = "x000";
	long fd;

	(void)worker;
	name[1] = (char)('0' + round / 100);
	name[2] = (char)('0' + round / 10 % 10);
	name[3] = (char)('0' + round % 10);
	fd = S4(SYS_openat, AT_FDCWD, name, O_CREAT | O_EXCL | O_RDWR, 0600);
	if (fd < 0)
		return fd == -EEXIST ? 0 : 53;
	__atomic_fetch_add(&g_made[round], 1, __ATOMIC_ACQ_REL);
	return S1(SYS_close, fd) == 0 ? 0 : 54;
}

int smp_create_exclusive(void)
{
	int ret;
	int i;

	g_made = shared_page();
	CHECK(g_made != 0);
	ret = storm_run(excl_round);
	if (ret != CONF_PASS)
		return ret;
	for (i = 0; i < MAP_ROUNDS; i++)
		EXPECT(g_made[i], 1);
	return CONF_PASS;
}

/*
 * Every CPU makes files, renames them over names the others use, reads and
 * removes them. A shared name is a whole file or no file, and at the end the
 * directory has nothing left in it.
 */
static int name_round(int worker, int round)
{
	char own[] = "names/o0";
	char shared[] = "names/s0";
	char link[] = "names/l0";
	char buf[8];
	struct stat st;
	long fd;
	long r;

	if (round >= NAME_ROUNDS)
		return 0;
	own[7] = (char)('0' + worker);
	link[7] = (char)('0' + worker);
	shared[7] = (char)('0' + round % 3);
	fd = S4(SYS_openat, AT_FDCWD, own, O_CREAT | O_EXCL | O_WRONLY, 0600);
	if (fd < 0)
		return 60;
	if (S3(SYS_write, fd, "whole", 5) != 5 || S1(SYS_close, fd) != 0)
		return 61;
	if (S5(SYS_linkat, AT_FDCWD, own, AT_FDCWD, link, 0) != 0)
		return 62;
	if (S4(SYS_renameat, AT_FDCWD, own, AT_FDCWD, shared) != 0)
		return 63;
	if (S4(SYS_newfstatat, AT_FDCWD, own, &st, 0) != -ENOENT)
		return 64;
	fd = S4(SYS_openat, AT_FDCWD, shared, O_RDONLY, 0);
	if (fd < 0 && fd != -ENOENT)
		return 65;
	if (fd >= 0)
	{
		r = S3(SYS_read, fd, buf, sizeof(buf));
		if (S1(SYS_close, fd) != 0 || r != 5)
			return 66;
	}
	r = S3(SYS_unlinkat, AT_FDCWD, shared, 0);
	if (r != 0 && r != -ENOENT)
		return 67;
	return S3(SYS_unlinkat, AT_FDCWD, link, 0) == 0 ? 0 : 68;
}

int smp_name_storm(void)
{
	int ret;

	EXPECT(S3(SYS_mkdirat, AT_FDCWD, "names", 0755), 0);
	ret = storm_run(name_round);
	if (ret != CONF_PASS)
		return ret;
	EXPECT(S3(SYS_unlinkat, AT_FDCWD, "names", AT_REMOVEDIR), 0);
	return CONF_PASS;
}

/* Threads with their own open files add to one number under flock(2). */
static volatile int g_locked_sum;
static volatile int g_flock_done;

static int flock_round(int worker, int round)
{
	long fd = S4(SYS_openat, AT_FDCWD, "lock", O_CREAT | O_RDWR, 0600);
	int seen;

	(void)worker;
	(void)round;
	if (fd < 0)
		return 70;
	if (S2(SYS_flock, fd, LOCK_EX) != 0)
		return 71;
	seen = g_locked_sum;
	S0(SYS_sched_yield);
	g_locked_sum = seen + 1;
	/* The close is the unlock. */
	return S1(SYS_close, fd) == 0 ? 0 : 72;
}

static int flock_sum_round(int worker, int round)
{
	int ret = flock_round(worker, round);

	if (ret != 0 || round != MAP_ROUNDS - 1)
		return ret;
	/* The last of them to get here sees every addition. */
	__atomic_fetch_add(&g_flock_done, 1, __ATOMIC_ACQ_REL);
	if (spin_until(&g_flock_done, MAP_WORKERS, WAIT_MS) != 0)
		return 73;
	return g_locked_sum == MAP_WORKERS * MAP_ROUNDS ? 0 : 74;
}

int smp_flock_excludes(void)
{
	return storm_run(flock_sum_round);
}

static long posix_lock(long fd, int cmd, int type, long at)
{
	struct flock fl;

	memset(&fl, 0, sizeof(fl));
	fl.l_type = (short)type;
	fl.l_start = at;
	fl.l_len = 1;
	return S3(SYS_fcntl, fd, cmd, &fl);
}

/* Holds byte 0 and waits for byte 1. */
static int lock_waiter_child(long fd, long ready)
{
	if (posix_lock(fd, F_SETLKW, F_WRLCK, 0) != 0 || S3(SYS_write, ready, "x", 1) != 1)
		return 20;
	if (posix_lock(fd, F_SETLKW, F_WRLCK, 1) != 0)
		return 21;
	return posix_lock(fd, F_SETLK, F_UNLCK, 0) == 0 ? 0 : 22;
}

/*
 * A task that waited for a lock no longer waits for its owner once the
 * owner gave it up, though it has not run yet: the owner may wait for a
 * lock of that task. Before that, the same wait is a deadlock.
 */
int fs_posix_lock_deadlock(void)
{
	long fd, pid;
	int p[2];
	int status;
	char c;

	OK(fd, S4(SYS_openat, AT_FDCWD, "deadlk", O_CREAT | O_RDWR, 0600));
	EXPECT(S2(SYS_pipe2, p, 0), 0);
	for (int i = 0; i < LOCK_ROUNDS; i++)
	{
		EXPECT(posix_lock(fd, F_SETLK, F_WRLCK, 1), 0);
		OK(pid, rt_fork());
		if (pid == 0)
			rt_exit(lock_waiter_child(fd, p[1]));
		EXPECT(S3(SYS_read, p[0], &c, 1), 1);
		rt_sleep_ms(LOCK_BLOCKS_MS);
		EXPECT_ERR(posix_lock(fd, F_SETLKW, F_WRLCK, 0), EDEADLK);
		EXPECT(posix_lock(fd, F_SETLK, F_UNLCK, 1), 0);
		EXPECT(posix_lock(fd, F_SETLKW, F_WRLCK, 0), 0);
		EXPECT(conf_child_status(pid, &status, WAIT_MS), pid);
		EXPECT(status, 0);
		EXPECT(posix_lock(fd, F_SETLK, F_UNLCK, 0), 0);
	}
	return CONF_PASS;
}

/*
 * Every CPU grows, cuts, maps, reads and writes one memfd. The bytes are all
 * 'm': a page that was given back while in use would show something else.
 */
static long g_memfd;

static int memfd_round(int worker, int round)
{
	static const char fill[64] = "mmmmmmmmmmmmmmmmmmmmmmmmmmmmmmmm"
				     "mmmmmmmmmmmmmmmmmmmmmmmmmmmmmmm";
	char buf[64];
	long page = (worker * 7 + round) % 16;
	long r;
	long i;

	if (S4(SYS_pwrite64, g_memfd, fill, 63, page * PG) != 63)
		return 80;
	r = S4(SYS_pread64, g_memfd, buf, 63, page * PG);
	if (r < 0)
		return 81;
	for (i = 0; i < r; i++)
	{
		/* A page cut off and grown again reads as zeros. */
		if (buf[i] != 'm' && buf[i] != 0)
			return 82;
	}
	r = S6(SYS_mmap, 0, PG, PROT_READ, MAP_SHARED, g_memfd, 0);
	if (r < 0 && r > -4096)
		return 83;
	i = *(volatile char *)r;
	if (i != 'm' && i != 0)
		return 84;
	if (S2(SYS_munmap, r, PG) != 0)
		return 85;
	return S2(SYS_ftruncate, g_memfd, (1 + round % 8) * PG) == 0 ? 0 : 86;
}

int smp_memfd_storm(void)
{
	OK(g_memfd, S2(SYS_memfd_create, "storm", 0));
	EXPECT(S2(SYS_ftruncate, g_memfd, PG), 0);
	return storm_run(memfd_round);
}

/* Every CPU reads another file of /proc or /sys: each gets its own text. */
static int proc_round(int worker, int round)
{
	static const char *const files[][2] = {
		{ "/proc/version", "Linux version " },
		{ "/proc/meminfo", "MemTotal:" },
		{ "/proc/stat", "cpu  " },
		{ "/proc/self/status", "Name:" },
		{ "/proc/self/limits", "Limit " },
		{ "/proc/loadavg", "" },
		{ "/proc/cpuinfo", "processor" },
		{ "/sys/devices/system/cpu/online", "0" },
		{ "/proc/filesystems", "nodev" },
	};
	const char *const *f = files[(worker * 5 + round) %
				     (sizeof(files) / sizeof(files[0]))];
	char buf[512];
	long fd = S4(SYS_openat, AT_FDCWD, f[0], O_RDONLY, 0);
	long n;
	long i;

	if (fd == -ENOENT)
		return 0;
	if (fd < 0)
		return 70;
	n = S3(SYS_read, fd, buf, sizeof(buf));
	S1(SYS_close, fd);
	if (n <= 0)
		return 71;
	for (i = 0; f[1][i]; i++)
	{
		if (i >= n || buf[i] != f[1][i])
			return 72;
	}
	return 0;
}

int smp_proc_readers(void)
{
	if (S3(SYS_faccessat, AT_FDCWD, "/proc/stat", R_OK) != 0)
	{
		(void)S3(SYS_mkdirat, AT_FDCWD, "/proc", 0555);
		(void)S5(SYS_mount, "proc", "/proc", "proc", 0, 0);
	}
	return storm_run(proc_round);
}

/*
 * Every thread draws numbers of 64 bits: the generator never gives the same
 * one to two callers, nor twice to one.
 */
#define DRAW_WORDS 8
#define DRAW_SLOTS 16384

static unsigned long drawn[DRAW_SLOTS];

static int draw_round(int worker, int round)
{
	unsigned long word[DRAW_WORDS];
	int i;

	(void)worker;
	(void)round;
	if (S3(SYS_getrandom, word, sizeof(word), 0) != sizeof(word))
		return 20;
	for (i = 0; i < DRAW_WORDS; i++)
	{
		unsigned long at = word[i] % DRAW_SLOTS;

		for (;;)
		{
			unsigned long seen = 0;

			if (__atomic_compare_exchange_n(&drawn[at], &seen,
							word[i], 0,
							__ATOMIC_ACQ_REL,
							__ATOMIC_ACQUIRE))
				break;
			if (seen == word[i])
				return 21;
			at = (at + 1) % DRAW_SLOTS;
		}
	}
	return 0;
}

int smp_getrandom_never_repeats(void)
{
	return storm_run(draw_round);
}

/*
 * A name that becomes a FIFO while it is being opened opens as a FIFO, never
 * as a file with positions, and O_EXCL never opens what was already there.
 */
static int mknod_round(int worker, int round)
{
	long fd;
	long r;

	(void)round;
	if (worker % 2 == 0)
	{
		(void)S4(SYS_mknodat, AT_FDCWD, "becomes", S_IFIFO | 0600, 0);
		(void)S3(SYS_unlinkat, AT_FDCWD, "becomes", 0);
		return 0;
	}
	fd = S4(SYS_openat, AT_FDCWD, "becomes", O_RDONLY | O_NONBLOCK, 0);
	if (fd == -ENOENT)
		return 0;
	if (fd < 0)
		return 80;
	r = S3(SYS_lseek, fd, 0, SEEK_CUR);
	S1(SYS_close, fd);
	return r == -ESPIPE ? 0 : 81;
}

int smp_open_against_mknod(void)
{
	long fd;

	EXPECT(S4(SYS_mknodat, AT_FDCWD, "fifo", S_IFIFO | 0600, 0), 0);
	EXPECT_ERR(S4(SYS_openat, AT_FDCWD, "fifo",
		      O_CREAT | O_EXCL | O_RDWR, 0600), EEXIST);
	OK(fd, S4(SYS_openat, AT_FDCWD, "fifo", O_CREAT | O_RDWR, 0600));
	EXPECT(S1(SYS_close, fd), 0);
	return storm_run(mknod_round);
}

/*
 * Input devices are created and destroyed while others open, read and ask
 * their event nodes: an open finds the device, the next one, or none.
 */
static int input_round(int worker, int round)
{
	struct { unsigned short id[4]; char name[80]; unsigned int ff; } setup;
	struct { long sec, usec; unsigned short type, code; int value; } ev[2];
	char path[] = "/dev/input/event0";
	char name[80];
	long fd;
	long r;

	rt_fill(&setup, 0, sizeof(setup));
	rt_fill(ev, 0, sizeof(ev));
	if (worker % 2 == 0)
	{
		rt_copy(setup.name, "storm button", sizeof("storm button"));
		ev[0].type = 1;
		ev[0].code = 0x100;
		ev[0].value = 1;
		fd = S3(SYS_openat, AT_FDCWD, "/dev/uinput", O_RDWR);
		if (fd < 0)
			return 70;
		if (S3(SYS_ioctl, fd, 0x40045564UL, 1) != 0 ||
		    S3(SYS_ioctl, fd, 0x40045565UL, 0x100) != 0 ||
		    S3(SYS_ioctl, fd, 0x405c5503UL, &setup) != 0 ||
		    S3(SYS_ioctl, fd, 0x5501UL, 0) != 0)
			return 71;
		if (S3(SYS_write, fd, ev, sizeof(ev)) != sizeof(ev))
			return 72;
		return S1(SYS_close, fd) == 0 ? 0 : 73;
	}
	path[sizeof(path) - 2] = (char)('0' + (round + worker) % 8);
	fd = S3(SYS_openat, AT_FDCWD, path, O_RDWR | O_NONBLOCK);
	if (fd == -ENOENT || fd == -ENODEV || fd == -ENXIO)
		return 0;
	if (fd < 0)
		return 74;
	r = S3(SYS_ioctl, fd, 0x80504506UL, name);
	if (r < 0 && r != -ENODEV)
		return 75;
	r = S3(SYS_read, fd, ev, sizeof(ev));
	if (r < 0 && r != -ENODEV && r != -EAGAIN)
		return 76;
	return S1(SYS_close, fd) == 0 ? 0 : 77;
}

int smp_input_devices_come_and_go(void)
{
	long fd;

	(void)S3(SYS_mkdirat, AT_FDCWD, "/dev", 0755);
	(void)S5(SYS_mount, "devtmpfs", "/dev", "devtmpfs", 0, 0);
	fd = S3(SYS_openat, AT_FDCWD, "/dev/uinput", O_RDWR);
	if (fd < 0)
		return CONF_TCONF;
	EXPECT(S1(SYS_close, fd), 0);
	return storm_run(input_round);
}

/*
 * Some threads map a file and others read what /proc shows of that same
 * address space. The mapping reads the file, the report reads the mappings:
 * neither may wait for the other.
 */
static int maps_round(int worker, int round)
{
	char buf[256];
	long fd;
	long n;
	long r;

	if (worker % 2 == 0)
	{
		r = S6(SYS_mmap, 0, 4 * PG, PROT_READ, MAP_PRIVATE, g_memfd, 0);
		if (r < 0 && r > -4096)
			return 60;
		if (*(volatile char *)r != 'm')
			return 61;
		return S2(SYS_munmap, r, 4 * PG) == 0 ? 0 : 62;
	}
	fd = S4(SYS_openat, AT_FDCWD, round % 2 ? "/proc/self/maps" :
		"/proc/self/status", O_RDONLY, 0);
	if (fd < 0)
		return 63;
	n = S3(SYS_read, fd, buf, sizeof(buf));
	S1(SYS_close, fd);
	return n > 0 ? 0 : 64;
}

int smp_proc_maps_against_mmap(void)
{
	char page[PG];
	int i;

	for (i = 0; i < PG; i++)
		page[i] = 'm';
	OK(g_memfd, S4(SYS_openat, AT_FDCWD, "mapped", O_CREAT | O_RDWR, 0644));
	for (i = 0; i < 4; i++)
		EXPECT(S3(SYS_write, g_memfd, page, PG), PG);
	return storm_run(maps_round);
}

/* Threads on every CPU make, attach, use and remove segments of their own. */
static int shm_round(int worker, int round)
{
	int tag = worker * MAP_ROUNDS + round + 1;
	volatile int *p;
	long id = S3(SYS_shmget, IPC_PRIVATE, PG, 0600);
	long at;
	int ret = 0;

	if (id < 0)
		return 90;
	at = S3(SYS_shmat, id, 0, 0);
	if (at < 0 && at > -4096)
		return 91;
	p = (volatile int *)at;
	if (p[0] != 0)
		ret = 92;
	p[0] = tag;
	if (S3(SYS_shmctl, id, IPC_RMID, 0) != 0)
		return 93;
	if (p[0] != tag)
		ret = 94;
	if (S1(SYS_shmdt, at) != 0)
		return 95;
	return ret;
}

int smp_shm_storm(void)
{
	return storm_run(shm_round);
}

/*
 * A memfd and a file, both mapped, shrink and grow while other threads write
 * to them and have read(2) store into the mappings: every store lands in a
 * page of the object or is EFAULT, none in a page it dropped.
 */
static long g_trunc_fd[2];
static long g_trunc_map[2];
static long g_trunc_src;

static int trunc_round(int worker, int round)
{
	int which = round % 2;
	long fd = g_trunc_fd[which];
	long r;

	if (worker == 0)
		return S2(SYS_ftruncate, fd, round % 4 < 2 ? PG : 4 * PG) == 0 ?
			       0 : 100;
	if (worker == 1)
		return S4(SYS_pwrite64, fd, "w", 1, 2 * PG) == 1 ? 0 : 101;
	r = S4(SYS_pread64, g_trunc_src, g_trunc_map[which] + (round % 4) * PG,
	       PG, 0);
	/* Part of the page when it goes in the middle of the copy. */
	return (r > 0 && r <= PG) || r == -EFAULT ? 0 : 102;
}

int smp_truncate_against_faults(void)
{
	static char page[PG];
	int i;
	int ret;

	for (i = 0; i < PG; i++)
		page[i] = 's';
	OK(g_trunc_src, S4(SYS_openat, AT_FDCWD, "src", O_CREAT | O_RDWR, 0644));
	EXPECT(S3(SYS_write, g_trunc_src, page, PG), PG);
	OK(g_trunc_fd[0], S2(SYS_memfd_create, "t", 0));
	OK(g_trunc_fd[1], S4(SYS_openat, AT_FDCWD, "dst", O_CREAT | O_RDWR, 0644));
	for (i = 0; i < 2; i++)
		OK(g_trunc_map[i], S6(SYS_mmap, 0, 4 * PG, PROT_READ | PROT_WRITE,
				      MAP_SHARED, g_trunc_fd[i], 0));
	ret = storm_run(trunc_round);
	if (ret != CONF_PASS)
		return ret;
	for (i = 0; i < 2; i++)
	{
		volatile char *p = (volatile char *)g_trunc_map[i];

		EXPECT(S2(SYS_ftruncate, g_trunc_fd[i], 4 * PG), 0);
		p[3 * PG] = 'e';
		EXPECT(S4(SYS_pread64, g_trunc_fd[i], page, 1, 3 * PG), 1);
		CHECK(page[0] == 'e');
		EXPECT(S2(SYS_munmap, p, 4 * PG), 0);
		EXPECT(S1(SYS_close, g_trunc_fd[i]), 0);
	}
	EXPECT(S1(SYS_close, g_trunc_src), 0);
	return CONF_PASS;
}

/*
 * Tasks die by a fault while another one changes the protection of the memory
 * they share: that one has mmap_lock, and waits for the CPU they die on to drop
 * its TLB entries. The robust list they leave is read under that lock too, so
 * they do not wait for it with interrupts off.
 */
/* VM. */
#define SHARE_VM 0x00000100UL
#define DIE_ROUNDS 40

static long g_die_map;
static int g_die_over;

static int die_task(void *arg)
{
	long head[3];

	(void)arg;
	head[0] = (long)head;	/* robust_list_head: nothing is locked */
	head[1] = 0;
	head[2] = 0;
	if (S2(SYS_set_robust_list, head, sizeof(head)) != 0)
		return 1;
	/* Not to be executed. */
	((void (*)(void))g_die_map)();
	return 2;
}

static int die_round(int worker, int round)
{
	static char stacks[MAP_WORKERS][8192] __attribute__((aligned(16)));
	int status = 0;
	long pid;

	if (worker == 0)
	{
		volatile char *p = (volatile char *)g_die_map + PG;

		while (round == 0 && !__atomic_load_n(&g_die_over, __ATOMIC_ACQUIRE))
		{
			*p = 'd';
			if (S3(SYS_mprotect, p, PG, PROT_READ) != 0 ||
			    S3(SYS_mprotect, p, PG, PROT_READ | PROT_WRITE) != 0)
				return 110;
		}
		return 0;
	}
	if (worker != 1 || round >= DIE_ROUNDS)
		return 0;
	pid = rt_clone_fn(SHARE_VM | SIGCHLD, stacks[worker] + sizeof(stacks[worker]),
			  die_task, 0);
	if (pid < 0)
		return 111;
	if (conf_child_status(pid, &status, WAIT_MS) != pid)
		return 112;
	if (round == DIE_ROUNDS - 1)
		__atomic_store_n(&g_die_over, 1, __ATOMIC_RELEASE);
	return (status & 0x7f) == SIGSEGV ? 0 : 113;
}

int smp_die_against_mprotect(void)
{
	OK(g_die_map, S6(SYS_mmap, 0, 2 * PG, PROT_READ | PROT_WRITE,
			 MAP_PRIVATE | MAP_ANONYMOUS, -1, 0));
	return storm_run(die_round);
}

/*
 * Threads make threads while another ends the process. No thread made at
 * that moment is left behind: wait(2) reports a process once all are gone.
 */
#define RACE_ROUNDS 25
#define RACE_THREADS 4

static char g_race_stacks[RACE_THREADS][4096] __attribute__((aligned(16)));

static int race_linger(void *arg)
{
	(void)arg;
	for (;;)
		rt_sleep_ms(1000);
	return 0;
}

static int race_cloner(void *arg)
{
	long stack;

	(void)arg;
	/* A stack each: a new thread may start late, with the next one made. */
	for (;;)
	{
		stack = S6(SYS_mmap, 0, PG, PROT_READ | PROT_WRITE,
			   MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
		if (stack < 0 ||
		    rt_clone_fn(THREAD_FLAGS, (char *)stack + PG, race_linger,
				0) < 0)
			S0(SYS_sched_yield);
	}
	return 0;
}

int smp_clone_against_exit_group(void)
{
	int status = 0;
	int round;
	long pid;
	int a;
	int b;
	int i;

	if (!two_cpus(&a, &b))
		return CONF_TCONF;
	for (round = 0; round < RACE_ROUNDS; round++)
	{
		OK(pid, rt_fork());
		if (pid == 0)
		{
			for (i = 0; i < RACE_THREADS; i++)
			{
				if (rt_clone_fn(THREAD_FLAGS,
						g_race_stacks[i] + 4096,
						race_cloner, 0) < 0)
					rt_exit(2);
			}
			rt_sleep_ms(1 + round % 4);
			rt_exit(7);
		}
		EXPECT(conf_child_status(pid, &status, WAIT_MS), pid);
		EXPECT(status, 7 << 8);
	}
	return CONF_PASS;
}

/*
 * A process that forks and ends, over and over, so it is always a new one.
 * One kill(2) of its process group ends it: the child of a fork that was
 * under way takes the signal too.
 */
static void run_away(void)
{
	long pid;

	for (;;)
	{
		pid = rt_fork();
		if (pid > 0)
			S1(SYS_exit_group, 0);
		if (pid < 0)
			S0(SYS_sched_yield);
	}
}

int smp_fork_against_killpg(void)
{
	long start;
	long pid;
	long r;
	int round;
	int a;
	int b;
	int i;

	if (!two_cpus(&a, &b))
		return CONF_TCONF;
	EXPECT(S5(SYS_prctl, PR_SET_CHILD_SUBREAPER, 1, 0, 0, 0), 0);
	for (round = 0; round < RACE_ROUNDS; round++)
	{
		OK(pid, rt_fork());
		if (pid == 0)
		{
			S2(SYS_setpgid, 0, 0);
			for (i = 1; i < RACE_THREADS; i++)
			{
				if (rt_fork() == 0)
					run_away();
			}
			run_away();
		}
		(void)S2(SYS_setpgid, pid, pid);
		rt_sleep_ms(2 + round % 5);
		EXPECT(S2(SYS_kill, -pid, SIGKILL), 0);
		start = rt_now_ms();
		while ((r = S4(SYS_wait4, -1, 0, WNOHANG, 0)) != -ECHILD)
		{
			if (rt_now_ms() - start > WAIT_MS)
			{
				(void)S2(SYS_kill, -pid, SIGKILL);
				EXPECT(r, -ECHILD);
			}
			if (r == 0)
				rt_sleep_ms(1);
		}
	}
	return CONF_PASS;
}

/* Open the file only root may open, as who we are; 1: it went as it should. */
static int cred_worker(int cpu, int uid, volatile int *stop)
{
	long want = uid ? -EACCES : 0;
	long start = rt_now_ms();
	long fd;
	int fds[2];
	int i;

	if (pin(cpu) != 0 || (uid && S3(SYS_setresuid, uid, uid, uid) != 0))
		return 2;
	if ((fd = S4(SYS_openat, AT_FDCWD, "public", O_RDONLY, 0)) < 0)
		return 3;
	S1(SYS_close, fd);
	while (!*stop && rt_now_ms() - start < CRED_MS)
	{
		/* pipe2(2) looks at the IDs as well, for the user's limits. */
		for (i = 0; !uid && i < CRED_PIPES; i++)
		{
			if (S2(SYS_pipe2, fds, 0) != 0)
				return 6;
			S1(SYS_close, fds[0]);
			S1(SYS_close, fds[1]);
		}
		fd = S4(SYS_openat, AT_FDCWD, "secret", O_RDONLY, 0);
		if (fd >= 0)
			S1(SYS_close, fd);
		if ((fd < 0 ? fd : 0) != want)
		{
			*stop = 1;
			return uid ? 4 : 5;
		}
	}
	return 0;
}

/*
 * Permission checks use the IDs of the caller, whatever a process with
 * others does on another CPU at that moment.
 */
int smp_credentials_are_private(void)
{
	volatile int *stop;
	int status = 0;
	long pid[2];
	long fd;
	int a;
	int b;
	int i;

	if (S0(SYS_geteuid) != 0 || !two_cpus(&a, &b))
		return CONF_TCONF;
	stop = shared_page();
	EXPECT(stop != 0, 1);
	EXPECT(S3(SYS_fchmodat, AT_FDCWD, ".", 0755), 0);
	OK(fd, S4(SYS_openat, AT_FDCWD, "public", O_CREAT | O_WRONLY, 0644));
	S1(SYS_close, fd);
	OK(fd, S4(SYS_openat, AT_FDCWD, "secret", O_CREAT | O_WRONLY, 0600));
	S1(SYS_close, fd);
	for (i = 0; i < 2; i++)
	{
		OK(pid[i], rt_fork());
		if (pid[i] == 0)
			rt_exit(cred_worker(i ? b : a, i ? CRED_UID : 0, stop));
	}
	for (i = 0; i < 2; i++)
	{
		EXPECT(conf_child_status(pid[i], &status, WAIT_MS) >= 0, 1);
		EXPECT(status, 0);
	}
	return CONF_PASS;
}

static int race_exec(void *arg)
{
	char *argv[] = { (char *)conf_self, (char *)"--probe", (char *)"exit",
			 (char *)"7", 0 };

	spin_until(arg, 1, WAIT_MS);
	S3(SYS_execve, conf_self, argv, 0);
	rt_sleep_ms(WAIT_MS);
	return 0;
}

/*
 * Every thread calls execve(2) at once: one image runs, and it is the only
 * thread of the process that wait(2) reports.
 */
int smp_exec_from_every_thread(void)
{
	volatile int *go;
	int status = 0;
	int round;
	long pid;
	int a;
	int b;
	int i;

	if (!two_cpus(&a, &b))
		return CONF_TCONF;
	go = shared_page();
	EXPECT(go != 0, 1);
	for (round = 0; round < RACE_ROUNDS; round++)
	{
		*go = 0;
		OK(pid, rt_fork());
		if (pid == 0)
		{
			for (i = 0; i < RACE_THREADS; i++)
			{
				if (rt_clone_fn(THREAD_FLAGS,
						g_race_stacks[i] + 4096,
						race_exec, (void *)go) < 0)
					rt_exit(2);
			}
			*go = 1;
			race_exec((void *)go);
		}
		EXPECT(conf_child_status(pid, &status, WAIT_MS), pid);
		EXPECT(status, 7 << 8);
	}
	return CONF_PASS;
}

static int map_forever(void *arg)
{
	long p;

	(void)arg;
	for (;;)
	{
		p = S6(SYS_mmap, 0, 4 * PG, PROT_READ | PROT_WRITE,
		       MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
		if (p > 0)
		{
			*(volatile char *)p = 1;
			S2(SYS_munmap, p, 4 * PG);
		}
	}
	return 0;
}

/*
 * A process dumps core while its other threads map and unmap on every CPU:
 * the dump sees an address space at rest.
 */
int smp_core_dump_with_threads(void)
{
	struct rlimit lim = { CORE_LIMIT, CORE_LIMIT };
	int status = 0;
	struct stat st;
	int round;
	long pid;
	int a;
	int b;
	int i;

	if (!conf_guest || !two_cpus(&a, &b))
		return CONF_TCONF;
	for (round = 0; round < CORE_ROUNDS; round++)
	{
		OK(pid, rt_fork());
		if (pid == 0)
		{
			S4(SYS_prlimit64, 0, RLIMIT_CORE, &lim, 0);
			for (i = 0; i < RACE_THREADS; i++)
			{
				if (rt_clone_fn(THREAD_FLAGS,
						g_race_stacks[i] + 4096,
						map_forever, 0) < 0)
					rt_exit(2);
			}
			rt_sleep_ms(1 + round % 4);
			S2(SYS_kill, S0(SYS_getpid), SIGSEGV);
			rt_sleep_ms(WAIT_MS);
		}
		EXPECT(conf_child_status(pid, &status, WAIT_MS), pid);
		EXPECT(status, SIGSEGV | 0x80);
		EXPECT(S4(SYS_newfstatat, AT_FDCWD, "core", &st, 0), 0);
		CHECK(st.st_size > 0);
		EXPECT(S3(SYS_unlinkat, AT_FDCWD, "core", 0), 0);
	}
	return CONF_PASS;
}

static volatile int *g_core_tid;	/* shared with the test */

static int spin_forever(void *arg)
{
	g_core_tid[(long)arg] = (int)S0(SYS_gettid);
	for (;;)
		__asm__ volatile("" ::: "memory");
	return 0;
}

static int sleep_forever(void *arg)
{
	g_core_tid[(long)arg] = (int)S0(SYS_gettid);
	for (;;)
		rt_sleep_ms(WAIT_MS);
	return 0;
}

/* Threads that run and that sleep; then the main one takes a SIGSEGV. */
static void crash_with_threads(void)
{
	struct rlimit lim = { CORE_LIMIT, CORE_LIMIT };
	volatile int *volatile bad = (volatile int *)8;
	long i;

	S4(SYS_prlimit64, 0, RLIMIT_CORE, &lim, 0);
	g_core_tid[0] = (int)S0(SYS_getpid);
	for (i = 1; i <= CORE_THREADS; i++)
	{
		if (rt_clone_fn(THREAD_FLAGS, g_race_stacks[i - 1] + 4096,
				i == 1 ? spin_forever : sleep_forever,
				(void *)i) < 0)
			rt_exit(2);
	}
	for (i = 1; i <= CORE_THREADS; i++)
	{
		while (g_core_tid[i] == 0)
			rt_sleep_ms(1);
	}
	/* Those that sleep are asleep by now. */
	rt_sleep_ms(20);
	*bad = 1;
	rt_exit(3);
}

/* 0 when the notes at @at of @len bytes are those of all the threads. */
static int check_thread_notes(const unsigned char *at, size_t len)
{
	int status[CORE_THREADS + 1] = { 0 };
	int fpregs = 0;
	int notes = 0;
	size_t off = 0;
	int i;

	while (off + sizeof(Elf64_Nhdr) <= len)
	{
		const Elf64_Nhdr *nh = (const void *)(at + off);
		const unsigned char *desc =
			at + off + sizeof(*nh) + ((nh->n_namesz + 3) & ~3U);
		unsigned long sp;
		int pid;

		off = (size_t)(desc - at) + ((nh->n_descsz + 3) & ~3U);
		if (off > len)
			return 1;
		fpregs += nh->n_type == NT_PRFPREG;
		if (nh->n_type != NT_PRSTATUS)
			continue;
		__builtin_memcpy(&pid, desc + PRSTATUS_PID, sizeof(pid));
		__builtin_memcpy(&sp, desc + PRSTATUS_REG + 8 * PRREG_SP,
				 sizeof(sp));
		/* The one that died is where a debugger starts. */
		if (notes++ == 0 && pid != g_core_tid[0])
			return 2;
		for (i = 0; i <= CORE_THREADS; i++)
		{
			if (pid != g_core_tid[i])
				continue;
			status[i]++;
			if (i > 0 && (sp <= (unsigned long)g_race_stacks[i - 1] ||
				      sp > (unsigned long)g_race_stacks[i - 1] + 4096))
				return 3;
		}
	}
	for (i = 0; i <= CORE_THREADS; i++)
	{
		if (status[i] != 1)
			return 4;
	}
	return fpregs == CORE_THREADS + 1 && notes == fpregs ? 0 : 5;
}

/* A core has the registers of all the threads, running or asleep. */
int core_dump_all_threads(void)
{
	static unsigned char notes[CORE_NOTES] __attribute__((aligned(8)));
	struct
	{
		Elf64_Ehdr eh;
		Elf64_Phdr ph;
	} head;
	int status = 0;
	long pid;
	long fd;

	if (!conf_guest)
		return CONF_TCONF;	/* its core(5) may be a pipe */
	OK(pid, S6(SYS_mmap, 0, 4096, PROT_READ | PROT_WRITE,
		   MAP_SHARED | MAP_ANONYMOUS, -1, 0));
	g_core_tid = (volatile int *)pid;
	OK(pid, rt_fork());
	if (pid == 0)
		crash_with_threads();
	EXPECT(conf_child_status(pid, &status, WAIT_MS), pid);
	EXPECT(status, SIGSEGV | 0x80);
	OK(fd, S4(SYS_openat, AT_FDCWD, "core", O_RDONLY, 0));
	EXPECT(S3(SYS_read, fd, &head, sizeof(head)), sizeof(head));
	EXPECT(head.ph.p_type, PT_NOTE);
	CHECK(head.ph.p_filesz < sizeof(notes));
	EXPECT(S4(SYS_pread64, fd, notes, head.ph.p_filesz, head.ph.p_offset),
	       head.ph.p_filesz);
	S1(SYS_close, fd);
	EXPECT(S3(SYS_unlinkat, AT_FDCWD, "core", 0), 0);
	EXPECT(check_thread_notes(notes, head.ph.p_filesz), 0);
	S2(SYS_munmap, g_core_tid, 4096);
	return CONF_PASS;
}

#define CORE_PHDRS 64

/* p_filesz of the segment at @addr of the file "core"; -1 without one. */
static long core_filesz_at(unsigned long addr)
{
	static Elf64_Phdr ph[CORE_PHDRS];
	Elf64_Ehdr eh;
	long fd = S4(SYS_openat, AT_FDCWD, "core", O_RDONLY, 0);
	long size = -1;
	int i;

	if (fd < 0)
		return -1;
	if (S3(SYS_read, fd, &eh, sizeof(eh)) == sizeof(eh) &&
	    eh.e_phnum <= CORE_PHDRS &&
	    S4(SYS_pread64, fd, ph, sizeof(ph[0]) * eh.e_phnum, eh.e_phoff) ==
		    (long)sizeof(ph[0]) * eh.e_phnum)
	{
		for (i = 0; i < eh.e_phnum; i++)
		{
			if (ph[i].p_type == PT_LOAD && ph[i].p_vaddr == addr)
				size = (long)ph[i].p_filesz;
		}
	}
	S1(SYS_close, fd);
	return size;
}

/*
 * A private file mapping that was written and then made read-only, as the
 * RELRO of every program: a core has it, for a debugger finds the shared
 * libraries by it; and not one that only was read.
 */
int core_dump_relro(void)
{
	struct rlimit lim = { CORE_LIMIT, CORE_LIMIT };
	volatile int *volatile bad = (volatile int *)8;
	int status = 0;
	long clean;
	long fd;
	long pid;
	long relro;

	if (!conf_guest)
		return CONF_TCONF;	/* its core(5) may be a pipe */
	OK(fd, S4(SYS_openat, AT_FDCWD, "relro", O_RDWR | O_CREAT | O_TRUNC,
		  0600));
	EXPECT(S2(SYS_ftruncate, fd, 8192), 0);
	OK(relro, S6(SYS_mmap, 0, 4096, PROT_READ | PROT_WRITE, MAP_PRIVATE, fd,
		     4096));
	OK(clean, S6(SYS_mmap, 0, 4096, PROT_READ, MAP_PRIVATE, fd, 4096));
	S1(SYS_close, fd);
	EXPECT(S3(SYS_unlinkat, AT_FDCWD, "relro", 0), 0);
	*(volatile int *)relro = 1;
	EXPECT(S3(SYS_mprotect, relro, 4096, PROT_READ), 0);
	OK(pid, rt_fork());
	if (pid == 0)
	{
		S4(SYS_prlimit64, 0, RLIMIT_CORE, &lim, 0);
		*bad = 1;
		rt_exit(3);
	}
	EXPECT(conf_child_status(pid, &status, WAIT_MS), pid);
	EXPECT(status, SIGSEGV | 0x80);
	EXPECT(core_filesz_at((unsigned long)relro), 4096);
	EXPECT(core_filesz_at((unsigned long)clean), 0);
	EXPECT(S3(SYS_unlinkat, AT_FDCWD, "core", 0), 0);
	S2(SYS_munmap, relro, 4096);
	S2(SYS_munmap, clean, 4096);
	return CONF_PASS;
}

static long g_crash_fd;

/* A thread of a crashing process: maps and unmaps a file until it ends. */
static int map_file_forever(void *arg)
{
	long p;

	(void)arg;
	for (;;)
	{
		p = S6(SYS_mmap, 0, PG, PROT_READ, MAP_SHARED, g_crash_fd, 0);
		if (p >= 0)
		{
			(void)*(volatile char *)p;
			S2(SYS_munmap, p, PG);
		}
	}
	return 0;
}

/*
 * A process with threads on every CPU and file mappings dies of SIGSEGV
 * while its parent waits for it and exits, or exits at once and leaves it
 * to the subreaper. Every task is reaped once: nothing is freed twice.
 */
int smp_crash_with_threads_parent_exits(void)
{
	struct rlimit lim = { 0, 0 };
	long start;
	long pid;
	long r;
	int status;
	int round;
	int a;
	int b;
	int i;

	if (!two_cpus(&a, &b))
		return CONF_TCONF;
	OK(g_crash_fd, conf_creat("crashmap", "contents"));
	EXPECT(S5(SYS_prctl, PR_SET_CHILD_SUBREAPER, 1, 0, 0, 0), 0);
	for (round = 0; round < 4 * RACE_ROUNDS; round++)
	{
		OK(pid, rt_fork());
		if (pid == 0)
		{
			long child = rt_fork();

			if (child == 0)
			{
				S4(SYS_prlimit64, 0, RLIMIT_CORE, &lim, 0);
				for (i = 0; i < RACE_THREADS; i++)
				{
					if (rt_clone_fn(THREAD_FLAGS,
							g_race_stacks[i] + 4096,
							map_file_forever, 0) < 0)
						rt_exit(2);
				}
				rt_sleep_ms(1 + round % 3);
				S2(SYS_kill, S0(SYS_getpid), SIGSEGV);
				rt_sleep_ms(WAIT_MS);
			}
			if (child > 0 && round % 2 == 0)
				(void)S4(SYS_wait4, child, 0, 0, 0);
			rt_exit(0);
		}
		start = rt_now_ms();
		while ((r = S4(SYS_wait4, -1, &status, WNOHANG, 0)) != -ECHILD)
		{
			if (rt_now_ms() - start > WAIT_MS)
				EXPECT(r, -ECHILD);
			if (r == 0)
				rt_sleep_ms(1);
		}
	}
	EXPECT(S1(SYS_close, g_crash_fd), 0);
	return CONF_PASS;
}

/*
 * Processes on every CPU run out of memory together. Each ends by SIGKILL,
 * chosen by the OOM killer, or goes on: no access fails.
 */
int smp_out_of_memory(void)
{
	long pid[HOG_WORKERS];
	unsigned long at;
	int status = 0;
	long p;
	int a;
	int b;
	int i;

	if (!conf_guest || !two_cpus(&a, &b))
		return CONF_TCONF;
	for (i = 0; i < HOG_WORKERS; i++)
	{
		OK(pid[i], rt_fork());
		if (pid[i] != 0)
			continue;
		/* The runner stops at the kill of any other name. */
		S2(SYS_prctl, PR_SET_NAME, "conf-oom");
		p = S6(SYS_mmap, 0, HOG_BYTES, PROT_READ | PROT_WRITE,
		       MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
		if (p < 0 && p > -4096)
			rt_exit(2);
		for (at = 0; at < HOG_BYTES; at += PG)
			((volatile char *)p)[at] = 1;
		rt_exit(0);
	}
	for (i = 0; i < HOG_WORKERS; i++)
	{
		EXPECT(conf_child_status(pid[i], &status, 3 * WAIT_MS), pid[i]);
		rt_diag("status", status);
		CHECK(status == 0 || status == SIGKILL);
	}
	return CONF_PASS;
}

/* A copy of this image, marked @mark in the padding of its ELF header. */
static int marked_copy(const char *name, char mark, unsigned int mode)
{
	static char buf[65536];
	long in = S4(SYS_openat, AT_FDCWD, conf_self, O_RDONLY, 0);
	long out = S4(SYS_openat, AT_FDCWD, name, O_CREAT | O_WRONLY, 0755);
	long at = 0;
	long n;

	if (in < 0 || out < 0)
		return 1;
	while ((n = S3(SYS_read, in, buf, sizeof(buf))) > 0)
	{
		if (at == 0)
			buf[EI_NIDENT - 1] = mark;
		if (S3(SYS_write, out, buf, n) != n)
			return 2;
		at += n;
	}
	S1(SYS_close, in);
	S1(SYS_close, out);
	return n != 0 || S3(SYS_fchmodat, AT_FDCWD, name, mode) != 0 ? 3 : 0;
}

/* Run "cmd" as a user until @stop; each image says whether it may be root. */
static int setid_runner(int cpu, volatile int *stop)
{
	char *argv[] = { (char *)"cmd", (char *)"--probe", (char *)"setid", 0 };
	int status;
	long pid;

	if (pin(cpu) != 0 || S3(SYS_setresuid, CRED_UID, CRED_UID, CRED_UID))
		return 2;
	while (!*stop)
	{
		pid = rt_fork();
		if (pid < 0)
			return 3;
		if (pid == 0)
		{
			S3(SYS_execve, "cmd", argv, 0);
			rt_exit(9);
		}
		status = -1;
		if (S4(SYS_wait4, pid, &status, 0, 0) != pid)
			return 4;
		if (status != 0)
			return RT_EXITED(status) ? 10 + RT_EXITCODE(status) : 5;
	}
	return 0;
}

/*
 * execve(2) of a name that changes between a set-user-ID file of root and a
 * plain one: the image that runs gets the IDs of its own file.
 */
int smp_exec_setid_swap(void)
{
	static const char *const file[2] = { "plain", "setid" };
	volatile int *stop;
	long start;
	int status = 0;
	long pid;
	int a;
	int b;
	int i;

	if (S0(SYS_geteuid) != 0 || !two_cpus(&a, &b))
		return CONF_TCONF;
	stop = shared_page();
	EXPECT(stop != 0, 1);
	EXPECT(S3(SYS_fchmodat, AT_FDCWD, ".", 0755), 0);
	EXPECT(marked_copy("plain", 'P', 0755), 0);
	EXPECT(marked_copy("setid", 'S', 04755), 0);
	EXPECT(S5(SYS_linkat, AT_FDCWD, "plain", AT_FDCWD, "cmd", 0), 0);
	OK(pid, rt_fork());
	if (pid == 0)
		rt_exit(setid_runner(b, stop));
	start = rt_now_ms();
	for (i = 1; rt_now_ms() - start < CRED_MS; i = !i)
	{
		EXPECT(S5(SYS_linkat, AT_FDCWD, file[i], AT_FDCWD, "next", 0),
		       0);
		EXPECT(S4(SYS_renameat, AT_FDCWD, "next", AT_FDCWD, "cmd"), 0);
		if (S4(SYS_wait4, pid, &status, WNOHANG, 0) == pid)
			break;
	}
	*stop = 1;
	if (rt_now_ms() - start >= CRED_MS)
		EXPECT(conf_child_status(pid, &status, WAIT_MS), pid);
	EXPECT(status, 0);
	return CONF_PASS;
}

/* Processes that fork, exit and change CPU at the same time. */
#define STORM_WORKERS 6
#define STORM_ROUNDS 40

static int storm_worker(unsigned long mask, int seed)
{
	int status = 0;
	int cpu = seed;
	long pid;
	int i;

	for (i = 0; i < STORM_ROUNDS; i++)
	{
		do
			cpu = (cpu + 1) % 64;
		while (!(mask >> cpu & 1));
		pid = rt_fork();
		if (pid < 0)
			return 2;
		if (pid == 0)
		{
			if (pin(cpu) != 0 || on_cpu() != cpu)
				rt_exit(3);
			rt_exit(40);
		}
		if (pin(cpu) != 0 || on_cpu() != cpu)
			return 4;
		if (rt_wait(pid, &status, 0) != pid)
			return 5;
		if (!RT_EXITED(status) || RT_EXITCODE(status) != 40)
			return 6;
	}
	return 0;
}

int smp_fork_affinity_storm(void)
{
	unsigned long mask = online_mask();
	long pid[STORM_WORKERS];
	int status = 0;
	int i;

	for (i = 0; i < STORM_WORKERS; i++)
	{
		OK(pid[i], rt_fork());
		if (pid[i] == 0)
			rt_exit(storm_worker(mask, i));
	}
	for (i = 0; i < STORM_WORKERS; i++)
	{
		EXPECT(conf_child_status(pid[i], &status, WAIT_MS), pid[i]);
		EXPECT(status, 0);
	}
	return CONF_PASS;
}

/*
 * Each worker drives a pty of its own, whose echo and output cross, while
 * the others open and leave theirs and look at slaves by name: the number
 * goes from one master to the next, and no byte with it.
 */
static int pty_round(int worker, int round)
{
	char path[] = "/dev/pts/0";
	char sent[64];
	char got[64];
	struct termios t;
	unsigned int n;
	int unlock = 0;
	long master;
	long slave;
	long other;
	long done = 0;
	long r;

	master = S3(SYS_openat, AT_FDCWD, "/dev/ptmx", O_RDWR | O_NOCTTY);
	if (master == -ENOSPC)
		return 0;
	if (master < 0)
		return 80;
	if (S3(SYS_ioctl, master, TIOCGPTN, &n) != 0 || n > 9 ||
	    S3(SYS_ioctl, master, TIOCSPTLCK, &unlock) != 0)
		return 81;
	path[sizeof(path) - 2] = (char)('0' + n);
	slave = S3(SYS_openat, AT_FDCWD, path, O_RDWR | O_NOCTTY);
	if (slave < 0)
		return 82;
	if (S3(SYS_ioctl, slave, TCGETS, &t) != 0)
		return 83;
	t.c_lflag &= ~(unsigned int)(ICANON | ECHO | ISIG);
	t.c_oflag = 0;
	t.c_cc[VMIN] = 1;
	t.c_cc[VTIME] = 0;
	if (S3(SYS_ioctl, slave, TCSETS, &t) != 0)
		return 84;

	rt_fill(sent, 'a' + (worker + round) % 26, sizeof(sent));
	if (S3(SYS_write, slave, sent, sizeof(sent)) != sizeof(sent) ||
	    S3(SYS_write, master, sent, sizeof(sent)) != sizeof(sent))
		return 85;
	if (S3(SYS_read, master, got, sizeof(got)) != sizeof(got) ||
	    !rt_memeq(got, sent, sizeof(got)))
		return 86;
	while (done < (long)sizeof(got))
	{
		r = S3(SYS_read, slave, got + done, sizeof(got) - (size_t)done);
		if (r <= 0)
			return 87;
		done += r;
	}
	if (!rt_memeq(got, sent, sizeof(got)))
		return 88;

	path[sizeof(path) - 2] = (char)('0' + (n + 1) % 8);
	other = S3(SYS_openat, AT_FDCWD, path, O_RDWR | O_NOCTTY | O_NONBLOCK);
	if (other >= 0)
		S1(SYS_close, other);
	else if (other != -ENOENT && other != -EIO && other != -ENXIO)
		return 89;

	if (S1(SYS_close, round % 2 ? master : slave) != 0)
		return 90;
	r = S3(SYS_read, round % 2 ? slave : master, got, sizeof(got));
	if (r != (round % 2 ? 0 : -EIO))
		return 91;
	return S1(SYS_close, round % 2 ? slave : master) == 0 ? 0 : 92;
}

int smp_pty_come_and_go(void)
{
	return storm_run(pty_round);
}

#define CHAT_PORT 21000
#define CHAT_LEN  32

static unsigned int chat_name(struct sockaddr_un *a, int worker)
{
	rt_fill(a, 0, sizeof(*a));
	a->sun_family = AF_UNIX;
	rt_copy(a->sun_path, "\0chat0", 6);
	a->sun_path[5] = (char)('0' + worker % MAP_WORKERS);
	return (unsigned int)offsetof(struct sockaddr_un, sun_path) + 6;
}

/* One byte and @fd for the listener of @worker, if it is there. */
static int chat_pass_fd(int worker, long fd)
{
	union
	{
		char buf[CMSG_SPACE(sizeof(int))];
		struct cmsghdr align;
	} ctl;
	struct sockaddr_un name;
	struct iovec iov = { "x", 1 };
	struct msghdr m;
	unsigned int len = chat_name(&name, worker);
	long s = S3(SYS_socket, AF_UNIX, SOCK_STREAM | SOCK_NONBLOCK, 0);
	long r;

	if (s < 0)
		return 80;
	r = S3(SYS_connect, s, &name, len);
	if (r != 0)
	{
		S1(SYS_close, s);
		return r == -ECONNREFUSED || r == -EAGAIN ? 0 : 81;
	}
	rt_fill(&m, 0, sizeof(m));
	rt_fill(&ctl, 0, sizeof(ctl));
	m.msg_iov = &iov;
	m.msg_iovlen = 1;
	m.msg_control = ctl.buf;
	m.msg_controllen = sizeof(ctl.buf);
	ctl.align.cmsg_level = SOL_SOCKET;
	ctl.align.cmsg_type = SCM_RIGHTS;
	ctl.align.cmsg_len = CMSG_LEN(sizeof(int));
	rt_copy(CMSG_DATA(&ctl.align), &fd, sizeof(int));
	r = S3(SYS_sendmsg, s, &m, MSG_NOSIGNAL);
	S1(SYS_close, s);
	return r == 1 || r == -EPIPE || r == -ECONNRESET ? 0 : 82;
}

/* Every datagram for the port of @worker is whole, whoever sent it. */
static int chat_udp(int worker, int round)
{
	struct sockaddr_in a;
	char got[CHAT_LEN * 2];
	char sent[CHAT_LEN];
	long s;
	long r;
	int i;

	rt_fill(&a, 0, sizeof(a));
	a.sin_family = AF_INET;
	a.sin_addr.s_addr = __builtin_bswap32(0x7F000001U);
	a.sin_port = __builtin_bswap16((unsigned short)(CHAT_PORT + worker));
	s = S3(SYS_socket, AF_INET, SOCK_DGRAM | SOCK_NONBLOCK, 0);
	if (s < 0 || S3(SYS_bind, s, &a, sizeof(a)) != 0)
		return 84;
	rt_fill(sent, 'a' + (worker + round) % 26, sizeof(sent));
	for (i = 1; i < MAP_WORKERS; i++)
	{
		a.sin_port = __builtin_bswap16((unsigned short)
			(CHAT_PORT + (worker + i) % MAP_WORKERS));
		if (S6(SYS_sendto, s, sent, sizeof(sent), 0, &a, sizeof(a)) !=
		    sizeof(sent))
			return 85;
	}
	while ((r = S3(SYS_read, s, got, sizeof(got))) != -EAGAIN)
	{
		if (r != CHAT_LEN)
			return 86;
		for (i = 1; i < CHAT_LEN; i++)
		{
			if (got[i] != got[0])
				return 87;
		}
	}
	return S1(SYS_close, s) == 0 ? 0 : 88;
}

/*
 * Each worker listens, gives its neighbour the write end of a pipe, and
 * closes with what came accepted or not: the pipe ends for its reader when
 * the neighbour has, so no descriptor stays in a socket that is gone.
 */
static int chat_round(int worker, int round)
{
	struct sockaddr_un name;
	unsigned int len = chat_name(&name, worker);
	char c;
	int fds[2];
	int ret;
	long lst;
	long s;

	lst = S3(SYS_socket, AF_UNIX, SOCK_STREAM | SOCK_NONBLOCK, 0);
	if (lst < 0 || S3(SYS_bind, lst, &name, len) != 0 ||
	    S2(SYS_listen, lst, 2) != 0)
		return 70;
	if (S2(SYS_pipe2, fds, 0) != 0)
		return 71;
	ret = chat_pass_fd(worker + 1, fds[1]);
	if (ret == 0)
		ret = chat_udp(worker, round);
	if (ret != 0)
		return ret;
	S1(SYS_close, fds[1]);
	if (round % 2)
	{
		s = S4(SYS_accept4, lst, 0, 0, 0);
		if (s >= 0)
			S1(SYS_close, s);
		else if (s != -EAGAIN)
			return 72;
	}
	if (S1(SYS_close, lst) != 0)
		return 73;
	if (S3(SYS_read, fds[0], &c, 1) != 0)
		return 74;
	return S1(SYS_close, fds[0]) == 0 ? 0 : 75;
}

int smp_sockets_come_and_go(void)
{
	return storm_run(chat_round);
}

/*
 * Two CPUs append records of two buffers with writev(2) to one file: each
 * record stays whole.
 */
static int writev_records(int fd, char tag)
{
	struct iovec iov[2];
	char head[3];
	char tail[5];
	int i;

	for (i = 0; i < (int)sizeof(head); i++)
		head[i] = tag;
	for (i = 0; i < (int)sizeof(tail); i++)
		tail[i] = tag;
	iov[0].iov_base = head;
	iov[0].iov_len = sizeof(head);
	iov[1].iov_base = tail;
	iov[1].iov_len = sizeof(tail);
	for (i = 0; i < WRITEV_RECORDS; i++)
	{
		if (S3(SYS_writev, fd, iov, 2) != 8)
			return 3;
	}
	return 0;
}

int smp_writev_records(void)
{
	char rec[8];
	int status = 0;
	int cpu[2];
	long pid[2];
	long fd;
	long n = 0;
	int i;

	if (!two_cpus(&cpu[0], &cpu[1]))
		return CONF_TCONF;
	/* In memory: on a disk the writes are too far apart to meet. */
	OK(fd, S4(SYS_openat, AT_FDCWD, "/dev/shm/conf-v",
		  O_RDWR | O_CREAT | O_APPEND | O_TRUNC, 0600));
	EXPECT(S3(SYS_unlinkat, AT_FDCWD, "/dev/shm/conf-v", 0), 0);
	for (i = 0; i < 2; i++)
	{
		OK(pid[i], rt_fork());
		if (pid[i] == 0)
			rt_exit(pin(cpu[i]) ? 2 : writev_records(fd, 'a' + i));
	}
	for (i = 0; i < 2; i++)
	{
		EXPECT(conf_child_status(pid[i], &status, WAIT_MS), pid[i]);
		EXPECT(status, 0);
	}
	EXPECT(S3(SYS_lseek, fd, 0, SEEK_SET), 0);
	while (S3(SYS_read, fd, rec, sizeof(rec)) == sizeof(rec))
	{
		for (i = 1; i < 8; i++)
			CHECK(rec[i] == rec[0]);
		n++;
	}
	EXPECT(n, 2 * WRITEV_RECORDS);
	return CONF_PASS;
}

#define SCALE_MS 150
#define SCALE_WORKERS 4

/* One operation of worker @id on files of its own; 0 or -errno. */
static long scale_op(int kind, int id, long fd, char *page)
{
	char name[] = "scale0";
	char own[] = "sd0\0new"; /* a directory of this task's, or a file in it */
	struct stat st;
	long ret;

	name[5] = (char)('0' + id);
	switch (kind)
	{
	case 0:
		ret = S4(SYS_pread64, fd, page, PG, 0);
		return ret < 0 ? ret : 0;
	case 1:
		ret = S4(SYS_pwrite64, fd, page, PG, 0);
		return ret < 0 ? ret : 0;
	case 2:
		return S4(SYS_newfstatat, AT_FDCWD, name, &st, 0);
	case 3:
		ret = S4(SYS_openat, AT_FDCWD, name, O_RDWR, 0);
		return ret < 0 ? ret : S1(SYS_close, ret);
	case 4:
		name[4] = 'n';
		ret = S4(SYS_openat, AT_FDCWD, name, O_CREAT | O_RDWR, 0600);
		if (ret < 0)
			return ret;
		(void)S1(SYS_close, ret);
		return S3(SYS_unlinkat, AT_FDCWD, name, 0);
	case 6:
		/* Its only mapping: the page is read from the file each time. */
		ret = S6(SYS_mmap, 0, PG, PROT_READ, MAP_SHARED, fd, 0);
		if (ret < 0)
			return ret;
		(void)*(volatile char *)ret;
		return S2(SYS_munmap, ret, PG);
	case 7:
		ret = S4(SYS_openat, AT_FDCWD, "/proc/self/stat", O_RDONLY, 0);
		if (ret < 0)
			return ret;
		fd = ret;
		ret = S3(SYS_read, fd, page, PG);
		(void)S1(SYS_close, fd);
		return ret < 0 ? ret : 0;
	default:
		own[2] = name[5];
		own[3] = '/';
		ret = S4(SYS_openat, AT_FDCWD, own, O_CREAT | O_RDWR, 0600);
		if (ret == -ENOENT)
		{
			own[3] = '\0';
			return S3(SYS_mkdirat, AT_FDCWD, own, 0700);
		}
		if (ret < 0)
			return ret;
		(void)S1(SYS_close, ret);
		return S3(SYS_unlinkat, AT_FDCWD, own, 0);
	}
}

/* Operations of @kind that @workers tasks do together in SCALE_MS. */
static long scale_run(int kind, int workers, volatile long *shared)
{
	long pids[SCALE_WORKERS];
	long total = 0;
	int i;

	for (i = 0; i < SCALE_WORKERS + 1; i++)
		shared[i * 8] = 0;
	for (i = 0; i < workers; i++)
	{
		pids[i] = rt_fork();
		if (pids[i] == 0)
		{
			char name[] = "scale0";
			long page = S6(SYS_mmap, 0, PG, PROT_READ | PROT_WRITE,
				       MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
			long done = 0;
			long fd;

			name[5] = (char)('0' + i);
			*(volatile char *)page = 1;
			fd = S4(SYS_openat, AT_FDCWD, name, O_CREAT | O_RDWR, 0600);
			if (fd < 0 || S4(SYS_pwrite64, fd, page, PG, 0) != PG)
				rt_exit(1);
			while (!shared[SCALE_WORKERS * 8])
				;
			while (shared[SCALE_WORKERS * 8] == 1)
			{
				if (scale_op(kind, i, fd, (char *)page) != 0)
					rt_exit(2);
				done++;
			}
			shared[i * 8] = done;
			rt_exit(0);
		}
	}
	rt_sleep_ms(30);
	shared[SCALE_WORKERS * 8] = 1;
	rt_sleep_ms(SCALE_MS);
	shared[SCALE_WORKERS * 8] = 2;
	for (i = 0; i < workers; i++)
	{
		int status = 0;

		if (pids[i] < 0 || rt_wait(pids[i], &status, 0) != pids[i] || status != 0)
			return -1;
		total += shared[i * 8];
	}
	return total;
}

/*
 * How much more several tasks do than one, each on its own files. It only
 * reports: the figures depend on the machine that runs it.
 */
int smp_fs_scale(void)
{
	static const char *const names[] = { "read", "write", "stat", "open",
					     "create", "create-own", "map",
					     "proc-stat" };
	volatile long *shared;
	long page;
	int where;
	int kind;
	int n;

	OK(page, S6(SYS_mmap, 0, PG, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS, -1, 0));
	shared = (volatile long *)page;
	EXPECT(S3(SYS_mkdirat, AT_FDCWD, "ram", 0755), 0);
	for (where = 0; where < 2; where++)
	{
		if (where == 1)
		{
			if (S5(SYS_mount, "none", "ram", "tmpfs", 0, 0) != 0)
				break;
			EXPECT(S1(SYS_chdir, "ram"), 0);
		}
		for (kind = 0; kind < 8 - where; kind++)
		{
			char line[128];

			line[0] = '\0';
			rt_cat(line, sizeof(line), where ? "# scale tmpfs " : "# scale root ");
			rt_cat(line, sizeof(line), names[kind]);
			for (n = 1; n <= SCALE_WORKERS; n *= 2)
			{
				long ops = scale_run(kind, n, shared);

				CHECK(ops > 0);
				rt_cat(line, sizeof(line), " ");
				rt_catn(line, sizeof(line), ops * 1000 / SCALE_MS);
			}
			rt_cat(line, sizeof(line), " ops/s\n");
			(void)S3(SYS_write, 1, line, rt_strlen(line));
		}
	}
	if (where == 2)
	{
		EXPECT(S1(SYS_chdir, ".."), 0);
		EXPECT(S2(SYS_umount2, "ram", 0), 0);
	}
	EXPECT(S2(SYS_munmap, page, PG), 0);
	return CONF_PASS;
}

#define STORM_MS 600
#define STORM_DETACH 2 /* MNT_DETACH */
#define STORM_MOUNTS 11

/* One look at the mounts from the side: the errors a mount or umount explains. */
static int mount_storm_look(int turn, long fd)
{
	char info[] = "/proc/self/fdinfo/0";
	char buf[128];
	struct stat st;
	long ret;

	info[18] = (char)('0' + fd);
	switch (turn % 4)
	{
	case 0:
		ret = S4(SYS_newfstatat, AT_FDCWD, "storm/f", &st, 0);
		return ret == 0 || ret == -ENOENT;
	case 1:
		ret = S4(SYS_openat, AT_FDCWD, "storm/f", O_RDONLY, 0);
		/* Empty until the mounter writes its byte. */
		if (ret >= 0 && (unsigned long)S3(SYS_read, ret, buf, sizeof(buf)) > 1)
			return 0;
		return ret >= 0 ? S1(SYS_close, ret) == 0 : ret == -ENOENT;
	case 2:
		/* The directory under the mount, or the mount. */
		return S4(SYS_newfstatat, AT_FDCWD, "storm", &st, 0) == 0 &&
		       S_ISDIR(st.st_mode);
	default:
		ret = S4(SYS_openat, AT_FDCWD, info, O_RDONLY, 0);
		if (ret < 0)
			return 0;
		st.st_size = S3(SYS_read, ret, buf, sizeof(buf));
		(void)S1(SYS_close, ret);
		return st.st_size > 0;
	}
}

/*
 * A filesystem mounted and unmounted all the time while other CPUs walk into
 * it, read a file of it and ask which mount a file is on: they see it or the
 * directory below, and umount is done or EBUSY.
 */
int smp_mount_storm(void)
{
	volatile int *stop;
	long pids[3];
	long mounts = 0;
	long page;
	long end;
	long fd;
	int cpu[2];
	int i;

	if (!two_cpus(&cpu[0], &cpu[1]))
		return CONF_TCONF;
	(void)S3(SYS_mkdirat, AT_FDCWD, "/proc", 0555);
	(void)S5(SYS_mount, "proc", "/proc", "proc", 0, 0);
	OK(page, S6(SYS_mmap, 0, PG, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS, -1, 0));
	stop = (volatile int *)page;
	EXPECT(S3(SYS_mkdirat, AT_FDCWD, "storm", 0755), 0);
	if (S5(SYS_mount, "none", "storm", "tmpfs", 0, 0) != 0)
		return CONF_TCONF;
	EXPECT(S2(SYS_umount2, "storm", 0), 0);
	OK(fd, conf_creat("side", "x"));
	for (i = 0; i < 3; i++)
	{
		OK(pids[i], rt_fork());
		if (pids[i] == 0)
		{
			int turn = i;

			while (!*stop)
			{
				if (!mount_storm_look(turn++, fd))
					rt_exit(10 + (turn - 1) % 4);
			}
			rt_exit(0);
		}
	}
	end = rt_now_ms() + STORM_MS;
	/* A slow host does the same turns, in more time. */
	while (rt_now_ms() < end ||
	       (mounts < STORM_MOUNTS && rt_now_ms() < end + WAIT_MS))
	{
		long ret;

		EXPECT(S5(SYS_mount, "none", "storm", "tmpfs", 0, 0), 0);
		EXPECT(S1(SYS_close, conf_creat("storm/f", "x")), 0);
		while ((ret = S2(SYS_umount2, "storm", mounts % 3 == 0 ? STORM_DETACH : 0)) == -EBUSY)
			CHECK(rt_now_ms() < end + WAIT_MS);
		EXPECT(ret, 0);
		mounts++;
	}
	*stop = 1;
	rt_diag("mounts=", mounts);
	for (i = 0; i < 3; i++)
	{
		int status = 0;

		EXPECT(conf_child_status(pids[i], &status, WAIT_MS), pids[i]);
		EXPECT(status, 0);
	}
	CHECK(mounts >= STORM_MOUNTS);
	EXPECT(S1(SYS_close, fd), 0);
	return CONF_PASS;
}

/* One change below @dir, a name made and one removed: 0, or an errno but EROFS. */
static long remount_storm_change(const char *dir, const char *file)
{
	long ret = S4(SYS_openat, AT_FDCWD, file, O_CREAT | O_RDWR, 0600);

	if (ret >= 0)
	{
		(void)S4(SYS_pwrite64, ret, file, 4, 0);
		(void)S1(SYS_close, ret);
		ret = S3(SYS_unlinkat, AT_FDCWD, file, 0);
	}
	if (ret == 0)
		ret = S3(SYS_fchmodat, AT_FDCWD, dir, 0700);
	return ret == -EROFS || ret == -ENOENT || ret == -EEXIST ? 0 : ret;
}

/*
 * A filesystem turns read-only and back while other CPUs change it: that is
 * EBUSY or done, and once done nothing changes any more, not even by a call
 * that began before.
 */
int smp_remount_storm(void)
{
	static const char *const dirs[3] = { "storm/a", "storm/b", "storm/c" };
	static const char *const files[3] = { "storm/a/f", "storm/b/f", "storm/c/f" };
	volatile int *stop;
	long pids[3];
	long turns = 0;
	long late = 0;
	long page;
	long end;
	int cpu[2];
	int i;

	if (!two_cpus(&cpu[0], &cpu[1]))
		return CONF_TCONF;
	OK(page, S6(SYS_mmap, 0, PG, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS, -1, 0));
	stop = (volatile int *)page;
	EXPECT(S3(SYS_mkdirat, AT_FDCWD, "storm", 0755), 0);
	EXPECT(S5(SYS_mount, "none", "storm", "tmpfs", 0, 0), 0);
	for (i = 0; i < 3; i++)
	{
		EXPECT(S3(SYS_mkdirat, AT_FDCWD, dirs[i], 0700), 0);
		OK(pids[i], rt_fork());
		if (pids[i] == 0)
		{
			while (!*stop)
			{
				if (remount_storm_change(dirs[i], files[i]) != 0)
					rt_exit(1);
			}
			rt_exit(0);
		}
	}
	end = rt_now_ms() + STORM_MS;
	while (rt_now_ms() < end)
	{
		struct stat was[3];
		struct stat now;
		long ret = S5(SYS_mount, "", "storm", "", MS_REMOUNT | MS_RDONLY, 0);

		if (ret == -EBUSY)
			continue;
		EXPECT(ret, 0);
		for (i = 0; i < 3; i++)
			EXPECT(S4(SYS_newfstatat, AT_FDCWD, dirs[i], &was[i], 0), 0);
		for (i = 0; i < 300; i++)
		{
			const struct stat *w = &was[i % 3];

			EXPECT(S4(SYS_newfstatat, AT_FDCWD, dirs[i % 3], &now, 0), 0);
			late += now.st_mtim.tv_sec != w->st_mtim.tv_sec ||
				now.st_mtim.tv_nsec != w->st_mtim.tv_nsec ||
				now.st_ctim.tv_nsec != w->st_ctim.tv_nsec;
		}
		EXPECT(S5(SYS_mount, "", "storm", "", MS_REMOUNT, 0), 0);
		turns++;
	}
	*stop = 1;
	rt_diag("turns=", turns);
	for (i = 0; i < 3; i++)
	{
		int status = 0;

		EXPECT(conf_child_status(pids[i], &status, WAIT_MS), pids[i]);
		EXPECT(status, 0);
	}
	EXPECT(late, 0);
	CHECK(turns > 10);
	EXPECT(S2(SYS_umount2, "storm", 0), 0);
	return CONF_PASS;
}

/* What task @id does to names that others change next to it: 0, or a step. */
static int link_storm_turn(int id, const char *own, const char *name,
			   const char *sub)
{
	struct stat st;
	long fd;

	/* The name goes with the file others link, whichever unlinks last. */
	if (S5(SYS_linkat, AT_FDCWD, "ln/f", AT_FDCWD, name, 0) != 0)
		return 1;
	if (S3(SYS_unlinkat, AT_FDCWD, name, 0) != 0)
		return 2;
	/* Entries change while another task changes the mode of the directory. */
	if (S3(SYS_mkdirat, AT_FDCWD, sub, 0700) != 0)
		return 3;
	if (S3(SYS_fchmodat, AT_FDCWD, "ln", 0700 + id) != 0)
		return 4;
	if (S3(SYS_fchmodat, AT_FDCWD, own, 0711) != 0)
		return 5;
	fd = S4(SYS_openat, AT_FDCWD, sub, O_RDONLY | O_DIRECTORY, 0);
	if (fd < 0 || S3(SYS_unlinkat, AT_FDCWD, sub, AT_REMOVEDIR) != 0)
		return 6;
	(void)S1(SYS_close, fd);
	if (S4(SYS_newfstatat, AT_FDCWD, own, &st, 0) != 0 ||
	    (st.st_mode & 0777) != 0711 || st.st_nlink != 2)
		return 7;
	return 0;
}

/*
 * Tasks link and unlink one file, make and remove directories and change
 * modes at once, each in a directory of its own: every count is right in the
 * end, and the disk has as much room as before.
 */
int smp_link_storm(void)
{
	static const char *const own[3] = { "ln/a", "ln/b", "ln/c" };
	static const char *const name[3] = { "ln/a/f", "ln/b/f", "ln/c/f" };
	static const char *const sub[3] = { "ln/s0", "ln/s1", "ln/s2" };
	struct statfs was;
	struct statfs now;
	struct stat st;
	volatile int *stop;
	long pids[3];
	long page;
	int cpu[2];
	int i;

	if (!two_cpus(&cpu[0], &cpu[1]))
		return CONF_TCONF;
	OK(page, S6(SYS_mmap, 0, PG, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS, -1, 0));
	stop = (volatile int *)page;
	EXPECT(S3(SYS_mkdirat, AT_FDCWD, "ln", 0700), 0);
	for (i = 0; i < 3; i++)
		EXPECT(S3(SYS_mkdirat, AT_FDCWD, own[i], 0711), 0);
	EXPECT(S1(SYS_close, conf_creat("ln/f", "x")), 0);
	EXPECT(S2(SYS_statfs, "ln", &was), 0);
	for (i = 0; i < 3; i++)
	{
		OK(pids[i], rt_fork());
		if (pids[i] == 0)
		{
			int step = 0;

			while (!*stop && step == 0)
				step = link_storm_turn(i, own[i], name[i], sub[i]);
			rt_exit(step);
		}
	}
	rt_sleep_ms(STORM_MS);
	*stop = 1;
	for (i = 0; i < 3; i++)
	{
		int status = 0;

		EXPECT(conf_child_status(pids[i], &status, WAIT_MS), pids[i]);
		EXPECT(status, 0);
	}
	EXPECT(S4(SYS_newfstatat, AT_FDCWD, "ln/f", &st, 0), 0);
	EXPECT(st.st_nlink, 1);
	EXPECT(S4(SYS_newfstatat, AT_FDCWD, "ln", &st, 0), 0);
	EXPECT(st.st_nlink, 5);
	EXPECT(S2(SYS_statfs, "ln", &now), 0);
	EXPECT(now.f_ffree, was.f_ffree);
	/* The file's data can still be on its way to the disk. */
	CHECK(now.f_bfree <= was.f_bfree && was.f_bfree - now.f_bfree <= 1);
	return CONF_PASS;
}

/* A page of the file read_storm_change() changes: only what it ever put there. */
static int read_storm_look(long fd, char *page, int turn)
{
	long n = S4(SYS_pread64, fd, page, PG, (turn % 4) * PG);
	long i;

	if (n < 0 || n > PG)
		return 0;
	for (i = 0; i < n; i++)
	{
		/* Zeros are the hole a longer truncate leaves. */
		if (page[i] != 0 && (page[i] < 'a' || page[i] > 'z'))
			return 0;
	}
	return 1;
}

/* Write, cut, grow, and take and give back blocks with a file next to it. */
static int read_storm_change(long fd, char *page, int turn)
{
	long other;

	rt_fill(page, 'a' + turn % 26, PG);
	if (S4(SYS_pwrite64, fd, page, PG, (turn % 4) * PG) != PG)
		return 0;
	if (turn % 8 == 5 && S2(SYS_ftruncate, fd, (turn % 3) * 1000) != 0)
		return 0;
	if (turn % 8 == 6 && S2(SYS_ftruncate, fd, 4 * PG) != 0)
		return 0;
	/* Blocks the file gave back get bytes it never had. */
	rt_fill(page, '#', PG);
	other = S4(SYS_openat, AT_FDCWD, "other", O_CREAT | O_RDWR | O_TRUNC, 0600);
	if (other < 0 || S4(SYS_pwrite64, other, page, PG, 0) != PG)
		return 0;
	(void)S1(SYS_close, other);
	return S4(SYS_renameat, AT_FDCWD, "other", AT_FDCWD, "other2") == 0 &&
	       S3(SYS_unlinkat, AT_FDCWD, "other2", 0) == 0;
}

static int read_storm_in(volatile int *stop, int workers)
{
	long pids[3];
	long end;
	long page;
	long fd;
	int turns = 0;
	int i;

	OK(page, S6(SYS_mmap, 0, PG, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0));
	OK(fd, S4(SYS_openat, AT_FDCWD, "storm-f", O_CREAT | O_RDWR, 0600));
	*stop = 0;
	for (i = 0; i < workers; i++)
	{
		OK(pids[i], rt_fork());
		if (pids[i] == 0)
		{
			for (turns = i; !*stop; turns++)
			{
				if (!read_storm_look(fd, (char *)page, turns))
					rt_exit(2);
			}
			rt_exit(turns > i ? 0 : 3);
		}
	}
	/* Its readers have it open: the name is not what keeps it. */
	EXPECT(S3(SYS_unlinkat, AT_FDCWD, "storm-f", 0), 0);
	end = rt_now_ms() + STORM_MS / 2;
	while (rt_now_ms() < end)
		CHECK(read_storm_change(fd, (char *)page, turns++));
	*stop = 1;
	rt_diag("changes=", turns);
	for (i = 0; i < workers; i++)
	{
		int status = 0;

		EXPECT(conf_child_status(pids[i], &status, WAIT_MS), pids[i]);
		EXPECT(status, 0);
	}
	EXPECT(S1(SYS_close, fd), 0);
	EXPECT(S2(SYS_munmap, page, PG), 0);
	return CONF_PASS;
}

/*
 * read(2) on several CPUs of a file that another writes, cuts and grows, with
 * its blocks going to other files: never the bytes of those. On the root and
 * on tmpfs.
 */
int smp_read_storm(void)
{
	volatile int *stop;
	long page;
	int cpu[2];
	int r;

	if (!two_cpus(&cpu[0], &cpu[1]))
		return CONF_TCONF;
	OK(page, S6(SYS_mmap, 0, PG, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS, -1, 0));
	stop = (volatile int *)page;
	r = read_storm_in(stop, 3);
	if (r != CONF_PASS)
		return r;
	EXPECT(S3(SYS_mkdirat, AT_FDCWD, "ram", 0755), 0);
	if (S5(SYS_mount, "none", "ram", "tmpfs", 0, 0) != 0)
		return CONF_PASS;
	EXPECT(S1(SYS_chdir, "ram"), 0);
	r = read_storm_in(stop, 3);
	EXPECT(S1(SYS_chdir, ".."), 0);
	EXPECT(S2(SYS_umount2, "ram", 0), 0);
	return r;
}

#define WRITERS	    3
#define WRITE_PAGES 15 /* past the direct blocks of a 1 KB ext2 */

/*
 * One turn of a writer on its own file @fd: what it wrote is there, of the size
 * it gave it, through read(2) and through a mapping, and what the mapping
 * stores goes to the file.
 */
static int write_storm_turn(long fd, char *page, int turn, int who)
{
	struct stat st;
	char fill = (char)('A' + (turn * WRITERS + who) % 26);
	long map;
	int i;

	if (S2(SYS_ftruncate, fd, 0) != 0)
		return 2;
	for (i = 0; i < WRITE_PAGES; i++)
	{
		rt_fill(page, fill, PG);
		if (S4(SYS_pwrite64, fd, page, PG, i * PG) != PG)
			return 3;
	}
	if (S2(SYS_fstat, fd, &st) != 0 || st.st_size != WRITE_PAGES * PG)
		return 4;
	for (i = 0; i < WRITE_PAGES; i++)
	{
		if (S4(SYS_pread64, fd, page, PG, i * PG) != PG ||
		    page[0] != fill || page[PG / 2] != fill || page[PG - 1] != fill)
			return 5;
	}
	map = S6(SYS_mmap, 0, WRITE_PAGES * PG, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
	if (map < 0)
		return 6;
	i = turn % WRITE_PAGES;
	if (((volatile char *)map)[i * PG + 7] != fill)
		return 7;
	page[0] = '=';
	if (S4(SYS_pwrite64, fd, page, 1, i * PG) != 1 ||
	    ((volatile char *)map)[i * PG] != '=')
		return 8;
	((volatile char *)map)[i * PG + 1] = '+';
	if (S2(SYS_munmap, map, WRITE_PAGES * PG) != 0 ||
	    S4(SYS_pread64, fd, page, PG, i * PG) != PG || page[0] != '=' ||
	    page[1] != '+' || page[2] != fill)
		return 9;
	return 0;
}

/* The mode and the names of a file being written are what was last asked. */
static int write_storm_names(const char *name, int turn)
{
	struct stat st;
	uint32_t mode = 0600 | (uint32_t)(turn % 64);

	return S3(SYS_fchmodat, AT_FDCWD, name, mode) == 0 &&
	       S5(SYS_linkat, AT_FDCWD, name, AT_FDCWD, "again", 0) == 0 &&
	       S4(SYS_newfstatat, AT_FDCWD, name, &st, 0) == 0 &&
	       (st.st_mode & 07777) == mode && st.st_nlink == 2 &&
	       S3(SYS_unlinkat, AT_FDCWD, "again", 0) == 0 &&
	       S4(SYS_newfstatat, AT_FDCWD, name, &st, 0) == 0 &&
	       (st.st_mode & 07777) == mode && st.st_nlink == 1;
}

static int write_storm_in(volatile int *stop)
{
	static const char *const names[WRITERS] = { "w0", "w1", "w2" };
	struct statfs before;
	struct statfs after;
	long pids[WRITERS];
	long fds[WRITERS];
	long page;
	long end;
	int turns = 0;
	int i;

	OK(page, S6(SYS_mmap, 0, PG, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0));
	for (i = 0; i < WRITERS; i++)
		OK(fds[i], S4(SYS_openat, AT_FDCWD, names[i], O_CREAT | O_RDWR, 0600));
	EXPECT(S2(SYS_statfs, ".", &before), 0);
	*stop = 0;
	for (i = 0; i < WRITERS; i++)
	{
		OK(pids[i], rt_fork());
		if (pids[i] == 0)
		{
			int r = 0;

			for (turns = 0; r == 0 && !*stop; turns++)
				r = write_storm_turn(fds[i], (char *)page, turns, i);
			rt_exit(r);
		}
	}
	end = rt_now_ms() + STORM_MS / 2;
	while (rt_now_ms() < end)
	{
		CHECK(write_storm_names(names[turns % WRITERS], turns));
		turns++;
	}
	*stop = 1;
	rt_diag("changes=", turns);
	for (i = 0; i < WRITERS; i++)
	{
		int status = 0;

		EXPECT(conf_child_status(pids[i], &status, WAIT_MS), pids[i]);
		EXPECT(status, 0);
		EXPECT(S2(SYS_ftruncate, fds[i], 0), 0);
	}
	/* No block was given to two, nor lost. */
	EXPECT(S2(SYS_statfs, ".", &after), 0);
	EXPECT(after.f_bfree, before.f_bfree);
	for (i = 0; i < WRITERS; i++)
	{
		EXPECT(S1(SYS_close, fds[i]), 0);
		EXPECT(S3(SYS_unlinkat, AT_FDCWD, names[i], 0), 0);
	}
	EXPECT(S2(SYS_munmap, page, PG), 0);
	return CONF_PASS;
}

/*
 * write(2) and ftruncate(2) of several files at once, of one filesystem, while
 * their modes and links change: each has its own bytes, size, mode and links,
 * and the free blocks come back. On the root and on tmpfs.
 */
int smp_write_storm(void)
{
	volatile int *stop;
	long page;
	int cpu[2];
	int r;

	if (!two_cpus(&cpu[0], &cpu[1]))
		return CONF_TCONF;
	OK(page, S6(SYS_mmap, 0, PG, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS, -1, 0));
	stop = (volatile int *)page;
	r = write_storm_in(stop);
	if (r != CONF_PASS)
		return r;
	EXPECT(S3(SYS_mkdirat, AT_FDCWD, "ram", 0755), 0);
	if (S5(SYS_mount, "none", "ram", "tmpfs", 0, 0) != 0)
		return CONF_PASS;
	EXPECT(S1(SYS_chdir, "ram"), 0);
	r = write_storm_in(stop);
	EXPECT(S1(SYS_chdir, ".."), 0);
	EXPECT(S2(SYS_umount2, "ram", 0), 0);
	return r;
}

#define TREE_NAMES 6
#define TREE_DEPTH 200 /* moves put directories in directories */

/* Whether @r is 0 or what a race for the names of a tree can answer. */
static int tree_race(long r)
{
	return r == 0 || r == -ENOENT || r == -EEXIST || r == -ENOTEMPTY ||
	       r == -EISDIR || r == -ENOTDIR || r == -EINVAL;
}

/* "@dir/f@n" in @out. */
static void tree_name(char *out, const char *dir, uint32_t n)
{
	while (*dir)
		*out++ = *dir++;
	*out++ = '/';
	*out++ = 'f';
	*out++ = (char)('0' + n);
	*out = '\0';
}

/*
 * One operation on names that every worker uses: files of several links and
 * directories, that go from t0 to t1, one into the other, and back.
 */
static int tree_storm_op(uint32_t dice)
{
	static const char *const dirs[] = { "t0", "t1", "t0/a", "t1/a", "t1/a/b", "t0/b" };
	char from[] = "t0/a/b/f0";
	char to[] = "t0/a/b/f0";
	const char *a = dirs[dice % TREE_NAMES];
	const char *b = dirs[dice / 7 % TREE_NAMES];
	long r;

	tree_name(from, a, dice / 43 % 3);
	tree_name(to, b, dice / 131 % 3);
	switch (dice / 401 % 8)
	{
	case 0:
	case 1:
		r = S4(SYS_openat, AT_FDCWD, from, O_CREAT | O_EXCL | O_WRONLY, 0600);
		if (r < 0)
			return tree_race(r);
		return S3(SYS_write, r, "tree", 4) == 4 && S1(SYS_close, r) == 0;
	case 2:
		return tree_race(S5(SYS_linkat, AT_FDCWD, from, AT_FDCWD, to, 0));
	case 3:
		return tree_race(S4(SYS_renameat, AT_FDCWD, from, AT_FDCWD, to));
	case 4:
		return tree_race(S3(SYS_unlinkat, AT_FDCWD, from, 0));
	case 5:
		return dice % TREE_NAMES < 2 ||
		       tree_race(S3(SYS_mkdirat, AT_FDCWD, a, 0755));
	case 6:
		return dice % TREE_NAMES < 2 ||
		       tree_race(S3(SYS_unlinkat, AT_FDCWD, a, AT_REMOVEDIR));
	default:
		return dice % TREE_NAMES < 2 || dice / 7 % TREE_NAMES < 2 ||
		       tree_race(S4(SYS_renameat, AT_FDCWD, a, AT_FDCWD, b));
	}
}

/*
 * What is left in directory @fd is what its counts say, and goes. @depth keeps
 * a tree that holds itself from being walked for ever.
 */
static int tree_storm_clear(long fd, int depth)
{
	char buf[512];
	struct stat st;
	unsigned int below = 0;
	long n;
	long pos;

	if (depth > TREE_DEPTH || S2(SYS_fstat, fd, &st) != 0)
		return 0;
	/* From the start each time: removing moves what is behind. */
	while (S3(SYS_lseek, fd, 0, SEEK_SET) == 0 &&
	       (n = S3(SYS_getdents64, fd, buf, sizeof(buf))) > 0)
	{
		int removed = 0;

		for (pos = 0; pos < n; pos += ((struct dirent *)(buf + pos))->d_reclen)
		{
			const char *name = ((struct dirent *)(buf + pos))->d_name;
			long child;

			if (rt_streq(name, ".") || rt_streq(name, ".."))
				continue;
			removed = 1;
			if (S3(SYS_unlinkat, fd, name, 0) == 0)
				continue;
			child = S4(SYS_openat, fd, name, O_RDONLY | O_DIRECTORY, 0);
			if (child < 0 || !tree_storm_clear(child, depth + 1) ||
			    S1(SYS_close, child) != 0 ||
			    S3(SYS_unlinkat, fd, name, AT_REMOVEDIR) != 0)
				return 0;
			below++;
		}
		if (!removed)
			return st.st_nlink == 2 + below;
	}
	return 0;
}

static int tree_storm_in(volatile int *stop)
{
	struct statfs before;
	struct statfs after;
	long pids[WRITERS + 1];
	long end;
	long fd;
	int i;

	EXPECT(S3(SYS_mkdirat, AT_FDCWD, "t", 0755), 0);
	EXPECT(S1(SYS_chdir, "t"), 0);
	EXPECT(S2(SYS_statfs, ".", &before), 0);
	EXPECT(S3(SYS_mkdirat, AT_FDCWD, "t0", 0755), 0);
	EXPECT(S3(SYS_mkdirat, AT_FDCWD, "t1", 0755), 0);
	*stop = 0;
	for (i = 0; i <= WRITERS; i++)
	{
		OK(pids[i], rt_fork());
		if (pids[i] == 0)
		{
			uint32_t dice = 7919u * (uint32_t)(i + 1);

			while (!*stop)
			{
				dice = dice * 1103515245u + 12345u;
				if (!tree_storm_op(dice >> 8))
					rt_exit(2);
			}
			rt_exit(0);
		}
	}
	end = rt_now_ms() + STORM_MS / 2;
	while (rt_now_ms() < end)
		S0(SYS_sched_yield);
	*stop = 1;
	for (i = 0; i <= WRITERS; i++)
	{
		int status = 0;

		EXPECT(conf_child_status(pids[i], &status, WAIT_MS), pids[i]);
		EXPECT(status, 0);
	}
	OK(fd, S4(SYS_openat, AT_FDCWD, ".", O_RDONLY | O_DIRECTORY, 0));
	CHECK(tree_storm_clear(fd, 0));
	EXPECT(S1(SYS_close, fd), 0);
	/* Every inode and block came back, once. */
	EXPECT(S2(SYS_statfs, ".", &after), 0);
	EXPECT(after.f_ffree, before.f_ffree);
	EXPECT(after.f_bfree, before.f_bfree);
	EXPECT(S1(SYS_chdir, ".."), 0);
	EXPECT(S3(SYS_unlinkat, AT_FDCWD, "t", AT_REMOVEDIR), 0);
	return CONF_PASS;
}

/*
 * Names made, linked, moved and removed on several CPUs in the same tree, its
 * directories too: no directory below itself, link counts that agree, and
 * nothing lost or freed twice. On the root and on tmpfs.
 */
int smp_tree_storm(void)
{
	volatile int *stop;
	long page;
	int cpu[2];
	int r;

	if (!two_cpus(&cpu[0], &cpu[1]))
		return CONF_TCONF;
	OK(page, S6(SYS_mmap, 0, PG, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS, -1, 0));
	stop = (volatile int *)page;
	r = tree_storm_in(stop);
	if (r != CONF_PASS)
		return r;
	EXPECT(S3(SYS_mkdirat, AT_FDCWD, "ram", 0755), 0);
	if (S5(SYS_mount, "none", "ram", "tmpfs", 0, 0) != 0)
		return CONF_PASS;
	EXPECT(S1(SYS_chdir, "ram"), 0);
	r = tree_storm_in(stop);
	EXPECT(S1(SYS_chdir, ".."), 0);
	EXPECT(S2(SYS_umount2, "ram", 0), 0);
	return r;
}

#define ORPHAN_MS 400

/*
 * A file without a name that two CPUs close at once: whoever is last, its
 * inode and its blocks are free when both are done, written or not.
 */
int smp_orphan_closed_at_once(void)
{
	static const char *const disks[] = { "/dev/hdb", "/dev/vdb", "/dev/sda", 0 };
	volatile int *step = shared_page();
	struct statfs before;
	struct statfs after;
	long rounds = 0;
	long end;
	long pid;
	long fd;
	int status = 0;
	int a;
	int b;
	int r;

	if (!step || !two_cpus(&a, &b))
		return CONF_TCONF;
	r = conf_mount_scratch(disks, "ext2", "ext2");
	if (r != 0)
		return r;
	OK(pid, rt_fork());
	if (pid == 0)
	{
		pin(b);
		for (;;)
		{
			while (step[0] != 1 && step[0] != 9)
				;
			if (step[0] == 9)
				rt_exit(0);
			fd = S4(SYS_openat, AT_FDCWD, "t/o", O_RDONLY, 0);
			step[0] = 2;
			while (step[0] != 3)
				;
			S1(SYS_close, fd);
			step[0] = 4;
			if (fd < 0)
				rt_exit(1);
		}
	}
	EXPECT(pin(a), 0);
	EXPECT(S2(SYS_statfs, "t", &before), 0);
	after = before;
	end = rt_now_ms() + ORPHAN_MS;
	while (rt_now_ms() < end && after.f_ffree == before.f_ffree)
	{
		OK(fd, S4(SYS_openat, AT_FDCWD, "t/o", O_CREAT | O_EXCL | O_WRONLY, 0600));
		EXPECT(S3(SYS_write, fd, "gone", 4), 4);
		step[0] = 1;
		EXPECT(spin_until(step, 2, WAIT_MS), 0);
		EXPECT(S3(SYS_unlinkat, AT_FDCWD, "t/o", 0), 0);
		step[0] = 3;
		EXPECT(S1(SYS_close, fd), 0);
		EXPECT(spin_until(step, 4, WAIT_MS), 0);
		EXPECT(S2(SYS_statfs, "t", &after), 0);
		rounds++;
	}
	step[0] = 9;
	EXPECT(conf_child_status(pid, &status, WAIT_MS), pid);
	EXPECT(status, 0);
	rt_diag("rounds=", rounds);
	EXPECT(after.f_ffree, before.f_ffree);
	EXPECT(after.f_bfree, before.f_bfree);
	EXPECT(S2(SYS_umount2, "t", 0), 0);
	return CONF_PASS;
}

/*
 * What a program writes to the console does not get into the middle of a
 * line of the kernel log: tty_serial_onlcr.py looks for every one of these
 * on the serial port.
 */
#define LOG_LINES 100

int smp_log_lines_whole(void)
{
	static const char noise[] = "# ................................\n";
	char line[] = "IR0_LOG_LINE 000 abcdefghijklmnopqrstuvwxyz end\n";
	volatile int *stop = shared_page();
	int status = 0;
	long pid;
	long fd;
	int a;
	int b;
	int i;

	if (!conf_guest || !two_cpus(&a, &b))
		return CONF_TCONF;
	CHECK(stop != 0);
	(void)S5(SYS_mount, "devtmpfs", "/dev", "devtmpfs", 0, 0);
	OK(fd, S3(SYS_openat, AT_FDCWD, "/dev/kmsg", O_WRONLY));
	rt_diag("IR0_LOG_LINES", LOG_LINES);
	*stop = 0;
	OK(pid, rt_fork());
	if (pid == 0)
	{
		if (pin(b) != 0)
			rt_exit(2);
		while (!*stop)
			(void)S3(SYS_write, 1, noise, sizeof(noise) - 1);
		rt_exit(0);
	}
	EXPECT(pin(a), 0);
	for (i = 0; i < LOG_LINES; i++)
	{
		line[13] = (char)('0' + i / 100);
		line[14] = (char)('0' + i / 10 % 10);
		line[15] = (char)('0' + i % 10);
		(void)S3(SYS_write, fd, line, sizeof(line) - 1);
	}
	*stop = 1;
	EXPECT(conf_child_status(pid, &status, WAIT_MS), pid);
	EXPECT(status, 0);
	return CONF_PASS;
}

/*
 * Names are looked up while another CPU renames their neighbours, with a
 * short name and one that does not fit the dentry, and a third fills the
 * cache until it gives names up. A file nobody touches is always there, and
 * no name leads to the file of another.
 */
#define LOOK_MS 700
#define LOOK_WORKERS 4
#define LOOK_COLD 12000
#define LOOK_LONG "-a-name-that-does-not-fit-in-the-dentry-of-the-kernel"

static const char *const look_names[] = {
	"stay", "stay" LOOK_LONG, "flip", "flip" LOOK_LONG,
};

static int look_worker(int who, const unsigned long *ino)
{
	const long end = rt_now_ms() + LOOK_MS;
	char cold[] = "cold00000";
	struct stat st;
	long ret;
	int n;
	int i;

	for (n = 0; n % 64 || rt_now_ms() < end; n++)
	{
		if (who == 0)
		{
			i = 2 + (n & 1);
			if (S4(SYS_renameat, AT_FDCWD, look_names[i], AT_FDCWD,
			       look_names[i ^ 1]) != 0)
				return 1;
			continue;
		}
		if (who == 1)
		{
			for (i = 8, ret = n % LOOK_COLD; i > 3; i--, ret /= 10)
				cold[i] = (char)('0' + ret % 10);
			if (S4(SYS_newfstatat, AT_FDCWD, cold, &st, 0) != -ENOENT)
				return 2;
			continue;
		}
		i = n & 3;
		ret = S4(SYS_newfstatat, AT_FDCWD, look_names[i], &st, 0);
		if (ret != 0 && (i < 2 || ret != -ENOENT))
			return 3;
		if (ret == 0 && st.st_ino != ino[i < 2 ? i : 2])
			return 4;
	}
	/* "flip" has its first name again. */
	return who == 0 && (n & 1) &&
	       S4(SYS_renameat, AT_FDCWD, look_names[3], AT_FDCWD, look_names[2]) != 0;
}

int smp_lookup_storm(void)
{
	unsigned long ino[3];
	long pid[LOOK_WORKERS];
	struct stat st;
	int status = 0;
	long fd;
	int a;
	int b;
	int i;

	if (!conf_guest || !two_cpus(&a, &b))
		return CONF_TCONF;
	/* The root may be of a filesystem with short names. */
	EXPECT(S3(SYS_mkdirat, AT_FDCWD, "look", 0755), 0);
	EXPECT(S5(SYS_mount, "none", "look", "tmpfs", 0, 0), 0);
	EXPECT(S1(SYS_chdir, "look"), 0);
	for (i = 0; i < 3; i++)
	{
		OK(fd, S4(SYS_openat, AT_FDCWD, look_names[i], O_CREAT | O_RDWR, 0600));
		EXPECT(S2(SYS_fstat, fd, &st), 0);
		EXPECT(S1(SYS_close, fd), 0);
		ino[i] = st.st_ino;
	}
	for (i = 0; i < LOOK_WORKERS; i++)
	{
		OK(pid[i], rt_fork());
		if (pid[i] == 0)
			rt_exit(look_worker(i, ino));
	}
	for (i = 0; i < LOOK_WORKERS; i++)
	{
		EXPECT(conf_child_status(pid[i], &status, LOOK_MS + WAIT_MS), pid[i]);
		rt_diag("worker", i);
		EXPECT(status, 0);
	}
	EXPECT(S1(SYS_chdir, ".."), 0);
	EXPECT(S2(SYS_umount2, "look", 0), 0);
	return CONF_PASS;
}
