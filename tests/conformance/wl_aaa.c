// SPDX-License-Identifier: GPL-3.0-only
/*
 * IR0 Kernel — Core system software
 * Copyright (C) 2025-2026 Iván Rodriguez
 *
 * File: wl_aaa.c
 * Description: Workload profile "aaa": the pressure a demanding 3D game puts
 *              on the kernel. A game process runs a 60 Hz frame thread that
 *              hands a job to each worker thread every frame (futex);
 *              workers allocate and free heap blocks up to 60% of the
 *              budget, stream an asset file with pread(2) and mmap(2), and
 *              verify every page they read. Frame times are reported, not
 *              judged.
 */

#include "workload.h"

#include <sys/mman.h>
#include <sys/vfs.h>
#include <time.h>

#define FRAME_NS 16666667L
#define MAX_WORKERS 16
#define SLOTS 32
#define CHUNK_MIN (256UL * 1024UL)
#define CHUNK_MAX (8UL * MB)
#define STREAM_BUF (64UL * 1024UL)
#define WINDOW (1UL * MB)
#define HIST_MS 100

struct chunk
{
	unsigned char *p;
	unsigned long size;
	unsigned long tag;
};

struct worker
{
	int index;
	unsigned long rng;
	struct chunk slot[SLOTS];
	unsigned char buf[STREAM_BUF] __attribute__((aligned(16)));
	unsigned char stack[65536] __attribute__((aligned(16)));
};

/* Shared by the game's threads (one address space). */
static struct
{
	volatile int frame;
	volatile int done;
	volatile int stop;
	volatile int exited;
	int workers;
	int asset_fd;
	unsigned long asset_size;
	unsigned long heap_budget;
	volatile unsigned long heap_bytes;
	volatile unsigned long heap_peak;
	volatile long verify_errors;
	volatile long alloc_fail;
	volatile long io_errors;
	volatile unsigned long streamed;
	volatile long jobs;
} g;

static struct worker g_w[MAX_WORKERS];
static char g_asset[200];

/* What the game reports to init through a shared page. */
struct report
{
	long frames;
	long missed;
	long worst_ms;
	long p99_ms;
	unsigned long heap_peak;
	long verify_errors;
	long alloc_fail;
	long io_errors;
	unsigned long streamed;
	long jobs;
	long threads_left;
};

static unsigned long block_tag(unsigned long block)
{
	return (block + 1) * 0x9e3779b97f4a7c15UL ^ WL_SEED;
}

static unsigned long page_tag(unsigned long tag, unsigned long page)
{
	return tag ^ (page * 0xbf58476d1ce4e5b9UL);
}

/* --- worker jobs ------------------------------------------------------- */

static void heap_alloc(struct worker *w, struct chunk *c)
{
	unsigned long size = CHUNK_MIN +
		(next_rand(&w->rng) % (CHUNK_MAX - CHUNK_MIN)) / PG * PG;
	unsigned long have = __atomic_add_fetch(&g.heap_bytes, size,
						__ATOMIC_ACQ_REL);
	unsigned long peak = g.heap_peak;
	unsigned long i;
	long r;

	if (have > g.heap_budget)
	{
		__atomic_sub_fetch(&g.heap_bytes, size, __ATOMIC_ACQ_REL);
		return;
	}
	r = S6(SYS_mmap, 0, size, PROT_READ | PROT_WRITE,
	       MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
	if (is_err(r))
	{
		__atomic_sub_fetch(&g.heap_bytes, size, __ATOMIC_ACQ_REL);
		__atomic_add_fetch(&g.alloc_fail, 1, __ATOMIC_RELAXED);
		return;
	}
	c->p = (unsigned char *)r;
	c->size = size;
	c->tag = next_rand(&w->rng);
	for (i = 0; i < size / PG; i++)
	{
		unsigned long *word = (unsigned long *)(c->p + i * PG);

		word[0] = page_tag(c->tag, i);
		word[PG / sizeof(long) - 1] = ~page_tag(c->tag, i);
	}
	while (have > peak &&
	       !__atomic_compare_exchange_n(&g.heap_peak, &peak, have, 0,
					    __ATOMIC_RELAXED, __ATOMIC_RELAXED))
		;
}

static void heap_check(struct chunk *c)
{
	unsigned long i;

	for (i = 0; i < c->size / PG; i++)
	{
		unsigned long *word = (unsigned long *)(c->p + i * PG);

		if (word[0] != page_tag(c->tag, i) ||
		    word[PG / sizeof(long) - 1] != ~page_tag(c->tag, i))
		{
			__atomic_add_fetch(&g.verify_errors, 1, __ATOMIC_RELAXED);
			rt_puts("# verify heap page ");
			rt_putx((unsigned long)(c->p + i * PG));
			rt_puts(" reads wrong\n");
			return;
		}
	}
}

static void heap_free(struct chunk *c)
{
	heap_check(c);
	S2(SYS_munmap, c->p, c->size);
	__atomic_sub_fetch(&g.heap_bytes, c->size, __ATOMIC_ACQ_REL);
	c->p = 0;
}

static void check_block(const unsigned char *p, unsigned long block)
{
	if (*(const unsigned long *)p != block_tag(block))
	{
		__atomic_add_fetch(&g.verify_errors, 1, __ATOMIC_RELAXED);
		rt_puts("# verify asset block ");
		rt_putn((long)block);
		rt_puts(" reads wrong\n");
	}
}

static void stream_read(struct worker *w)
{
	unsigned long blocks = g.asset_size / STREAM_BUF;
	unsigned long off = next_rand(&w->rng) % blocks * STREAM_BUF;
	unsigned long i;
	long r = S4(SYS_pread64, g.asset_fd, w->buf, STREAM_BUF, off);

	if (r != (long)STREAM_BUF)
	{
		__atomic_add_fetch(&g.io_errors, 1, __ATOMIC_RELAXED);
		return;
	}
	for (i = 0; i < STREAM_BUF / PG; i++)
		check_block(w->buf + i * PG, off / PG + i);
	__atomic_add_fetch(&g.streamed, STREAM_BUF, __ATOMIC_RELAXED);
}

static void stream_map(struct worker *w)
{
	unsigned long windows = g.asset_size / WINDOW;
	unsigned long off = next_rand(&w->rng) % windows * WINDOW;
	unsigned long i;
	long r = S6(SYS_mmap, 0, WINDOW, PROT_READ, MAP_SHARED, g.asset_fd, off);

	if (is_err(r))
	{
		__atomic_add_fetch(&g.io_errors, 1, __ATOMIC_RELAXED);
		return;
	}
	for (i = 0; i < WINDOW / PG; i += 1 + next_rand(&w->rng) % 8)
		check_block((const unsigned char *)r + i * PG, off / PG + i);
	S2(SYS_munmap, r, WINDOW);
	__atomic_add_fetch(&g.streamed, WINDOW, __ATOMIC_RELAXED);
}

static void job(struct worker *w)
{
	struct chunk *c = &w->slot[next_rand(&w->rng) % SLOTS];
	unsigned long pick = next_rand(&w->rng) % 4;

	if (pick == 0)
		stream_read(w);
	else if (pick == 1)
		stream_map(w);
	else if (c->p)
		heap_free(c);
	else
		heap_alloc(w, c);
	__atomic_add_fetch(&g.jobs, 1, __ATOMIC_RELAXED);
}

static int worker_main(void *arg)
{
	struct worker *w = arg;
	int seen = 0;
	int i;

	for (;;)
	{
		int frame = __atomic_load_n(&g.frame, __ATOMIC_ACQUIRE);

		if (__atomic_load_n(&g.stop, __ATOMIC_ACQUIRE))
			break;
		if (frame == seen)
		{
			futex_wait(&g.frame, seen, 100000000L);
			continue;
		}
		seen = frame;
		job(w);
		if (__atomic_add_fetch(&g.done, 1, __ATOMIC_ACQ_REL) == g.workers)
			futex_wake(&g.done);
	}
	for (i = 0; i < SLOTS; i++)
	{
		if (w->slot[i].p)
			heap_free(&w->slot[i]);
	}
	__atomic_add_fetch(&g.exited, 1, __ATOMIC_ACQ_REL);
	return 0;
}

/* --- the game process -------------------------------------------------- */

static void game(struct report *rep)
{
	static long hist[HIST_MS + 1];
	long frames = WL_SEC * 1000000000L / FRAME_NS;
	long deadline = now_ns();
	long f;
	long n;
	long i;
	int k;

	for (k = 0; k < g.workers; k++)
	{
		g_w[k].index = k;
		g_w[k].rng = WL_SEED * 0x2545f4914f6cdd1dUL + (unsigned long)k + 1;
		if (rt_clone_fn(THREAD_FLAGS, g_w[k].stack + sizeof(g_w[k].stack),
				worker_main, &g_w[k]) < 0)
			rt_exit(2);
	}
	for (f = 0; f < frames; f++)
	{
		long start = now_ns();
		long took;
		struct timespec next;

		__atomic_store_n(&g.done, 0, __ATOMIC_RELEASE);
		__atomic_add_fetch(&g.frame, 1, __ATOMIC_ACQ_REL);
		futex_wake(&g.frame);
		while ((n = __atomic_load_n(&g.done, __ATOMIC_ACQUIRE)) < g.workers)
			futex_wait(&g.done, (int)n, 100000000L);
		took = (now_ns() - start) / 1000000L;
		if (f % 60 == 59)
		{
			put_n("# second ", (f + 1) / 60);
			put_n(" missed=", rep->missed);
			put_n(" worst_ms=", rep->worst_ms);
			put_mb(" heap_mb=", g.heap_bytes);
			put_mb(" streamed_mb=", g.streamed);
			rt_puts("\n");
		}
		hist[took > HIST_MS ? HIST_MS : took]++;
		if (took > rep->worst_ms)
			rep->worst_ms = took;
		deadline += FRAME_NS;
		if (now_ns() - deadline > FRAME_NS)
		{
			rep->missed++;
			deadline = now_ns();
			continue;
		}
		next.tv_sec = deadline / 1000000000L;
		next.tv_nsec = deadline % 1000000000L;
		S4(SYS_clock_nanosleep, CLOCK_MONOTONIC, TIMER_ABSTIME, &next, 0);
	}
	__atomic_store_n(&g.stop, 1, __ATOMIC_RELEASE);
	__atomic_add_fetch(&g.frame, 1, __ATOMIC_ACQ_REL);
	futex_wake(&g.frame);
	for (i = 0; i < 500 && __atomic_load_n(&g.exited, __ATOMIC_ACQUIRE) <
		    g.workers; i++)
		rt_sleep_ms(10);
	rep->frames = frames;
	for (i = 0, n = 0; i <= HIST_MS; i++)
	{
		n += hist[i];
		if (n * 100 >= frames * 99)
		{
			rep->p99_ms = i;
			break;
		}
	}
	rep->heap_peak = g.heap_peak;
	rep->verify_errors = g.verify_errors;
	rep->alloc_fail = g.alloc_fail;
	rep->io_errors = g.io_errors;
	rep->streamed = g.streamed;
	rep->jobs = g.jobs;
	rep->threads_left = g.workers - g.exited;
}

/* The asset file: blocks that each start with their tag. */
static int write_asset(unsigned long size)
{
	static unsigned char buf[STREAM_BUF];
	unsigned long off;
	unsigned long i;
	long fd = S4(SYS_openat, AT_FDCWD, g_asset,
		     O_RDWR | O_CREAT | O_TRUNC | O_CLOEXEC, 0644);

	if (fd < 0)
		return -1;
	for (off = 0; off < size; off += STREAM_BUF)
	{
		for (i = 0; i < STREAM_BUF / PG; i++)
			*(unsigned long *)(buf + i * PG) = block_tag(off / PG + i);
		if (S3(SYS_write, fd, buf, STREAM_BUF) != (long)STREAM_BUF)
			return -1;
	}
	S1(SYS_fsync, fd);
	g.asset_fd = (int)fd;
	return 0;
}

const char wl_profile[] = "aaa";

const char *wl_run(const struct wl_env *env)
{
	const char *reason = 0;
	struct report *rep;
	struct statfs fs;
	int status = 0;
	long pid;

	g_asset[0] = '\0';
	rt_cat(g_asset, sizeof(g_asset), env->base);
	rt_cat(g_asset, sizeof(g_asset), "/ir0wl-asset.");
	rt_catn(g_asset, sizeof(g_asset), env->self);
	g.workers = env->cpus * 2;
	if (g.workers > MAX_WORKERS)
		g.workers = MAX_WORKERS;
	g.heap_budget = env->budget / 100 * 60;
	g.asset_size = env->budget / 100 * 25 / WINDOW * WINDOW;
	if (S2(SYS_statfs, env->base, &fs) == 0 &&
	    g.asset_size > (unsigned long)fs.f_bavail * fs.f_bsize / 2)
		g.asset_size = (unsigned long)fs.f_bavail * fs.f_bsize / 2 /
			       WINDOW * WINDOW;
	if (g.asset_size < 4 * WINDOW)
		g.asset_size = 4 * WINDOW;
	put_n("# setup workers=", g.workers);
	put_mb(" heap_budget_mb=", g.heap_budget);
	put_mb(" asset_mb=", g.asset_size);
	rt_puts("\n");

	rep = (struct report *)S6(SYS_mmap, 0, PG, PROT_READ | PROT_WRITE,
				  MAP_SHARED | MAP_ANONYMOUS, -1, 0);
	if (is_err((long)rep) || write_asset(g.asset_size) != 0)
		return "setup";
	rt_fill(rep, 0, sizeof(*rep));
	pid = rt_fork();
	if (pid == 0)
	{
		game(rep);
		rt_exit(rep->threads_left ? 4 : 0);
	}
	if (pid < 0 || rt_wait(pid, &status, 0) != pid)
		reason = "game_wait";
	else if (!RT_EXITED(status) || RT_EXITCODE(status) != 0)
		reason = "game_died";
	S1(SYS_close, g.asset_fd);
	S3(SYS_unlinkat, AT_FDCWD, g_asset, 0);

	put_n("# metrics frames=", rep->frames);
	put_n(" missed=", rep->missed);
	put_n(" worst_ms=", rep->worst_ms);
	put_n(" p99_ms=", rep->p99_ms);
	put_n(" jobs=", rep->jobs);
	put_mb(" heap_peak_mb=", rep->heap_peak);
	put_mb(" streamed_mb=", rep->streamed);
	put_n(" alloc_fail=", rep->alloc_fail);
	put_n(" io_errors=", rep->io_errors);
	put_n(" verify_errors=", rep->verify_errors);
	put_n(" game_status=", status);
	rt_puts("\n");
	if (!reason && rep->verify_errors)
		reason = "verify";
	if (!reason && rep->io_errors)
		reason = "io";
	S2(SYS_munmap, rep, PG);
	return reason;
}
