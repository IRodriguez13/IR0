/* SPDX-License-Identifier: GPL-3.0-only */
/**
 * IR0 Kernel — Core system software
 * Copyright (C) 2026  Iván Rodriguez
 *
 * File: host_random_seam.c
 * Description: Host-test seam into the random number generator. It builds
 * the generator and its hash here, under names of their own, so that a
 * device interrupt can arrive in the middle of a hash update: after the
 * bytes are copied and before the pool counts them.
 */

#include <ir0/copy_user.h>
#include <ir0/cpu.h>
#include <ir0/crypto.h>
#include <ir0/file.h>
#include <ir0/random.h>
#include <ir0/sched.h>
#include <string.h>

#define memzero_explicit seam_memzero_explicit
#define cpu_random_seed seam_cpu_random_seed
#define timer_read seam_timer_read
#define copy_to_user seam_copy_to_user
#define copy_from_user seam_copy_from_user
#define cond_resched seam_cond_resched
#define noop_llseek seam_noop_llseek
#define blake2s_init seam_blake2s_init
#define blake2s_update seam_blake2s_update
#define blake2s_final seam_blake2s_final
#define random_init seam_random_init
#define add_device_randomness seam_add_device_randomness
#define add_interrupt_randomness seam_add_interrupt_randomness
#define get_random_bytes seam_get_random_bytes
#define get_random_u32 seam_get_random_u32
#define sys_getrandom seam_sys_getrandom
#define random_fops seam_random_fops

/* Enough for add_interrupt_randomness() to reach the shared pool. */
#define SEAM_INTERRUPTS 64

unsigned long host_arch_irq_depth(void);
void random_init(void);
void add_interrupt_randomness(uint32_t irq);

static struct blake2s_state input_pool;
static unsigned int seam_overruns;
static unsigned int seam_fired;

/* The CPU has no random instructions, and its counter only counts. */
static int cpu_random_seed(uint64_t *word)
{
	(void)word;
	return 0;
}

static uint64_t timer_read(void)
{
	static uint64_t now;

	return ++now;
}

/* random.c's calls for user memory and files, which no test here makes. */
static int copy_to_user(void *dst, const void *src, size_t n)
{
	memcpy(dst, src, n);
	return 0;
}

static int copy_from_user(void *dst, const void *src, size_t n)
{
	memcpy(dst, src, n);
	return 0;
}

static int cond_resched(void)
{
	return 0;
}

static int64_t noop_llseek(struct file *f, off_t offset, int whence)
{
	(void)f;
	(void)offset;
	(void)whence;
	return 0;
}

/* The devices interrupt now, if this CPU lets them. */
static void seam_interrupt(void)
{
	unsigned long flags;
	int i;

	if (host_arch_irq_depth() != 0)
		return;
	flags = irq_save();
	for (i = 0; i < SEAM_INTERRUPTS; i++)
		add_interrupt_randomness(1);
	irq_restore(flags);
	seam_fired++;
}

/* Whether @n bytes at @dst stay in the pool's block, if they start in it. */
static int seam_fits(const void *dst, size_t n)
{
	uintptr_t at = (uintptr_t)dst;
	uintptr_t buf = (uintptr_t)input_pool.buf;

	if (at < buf || at - buf >= 4 * sizeof(input_pool.buf))
		return 1;
	if (at - buf <= sizeof(input_pool.buf) &&
	    n <= sizeof(input_pool.buf) - (at - buf))
		return 1;
	/* Count it, and go on without the write that would hit the neighbours. */
	seam_overruns++;
	input_pool.buflen = 0;
	return 0;
}

static void seam_memcpy(void *dst, const void *src, size_t n)
{
	if (seam_fits(dst, n))
		memcpy(dst, src, n);
	seam_interrupt();
}

static void seam_memset(void *dst, int c, size_t n)
{
	if (seam_fits(dst, n))
		memset(dst, c, n);
}

#define memcpy(dst, src, n) seam_memcpy(dst, src, n)
#define memset(dst, c, n) seam_memset(dst, c, n)
#include <lib/crypto/blake2s.c>
#undef memcpy
#undef memset

#include <drivers/char/random.c>

/* Seed the generator while devices interrupt: the writes past the pool. */
unsigned int host_random_init_overruns(void)
{
	seam_overruns = 0;
	random_init();
	return seam_overruns;
}

/* One update with interrupts on, as a check that the seam delivers them. */
unsigned int host_random_seam_interrupts(void)
{
	struct blake2s_state other;

	seam_fired = 0;
	blake2s_init(&other, NULL, 0);
	blake2s_update(&other, "abc", 3);
	return seam_fired;
}
