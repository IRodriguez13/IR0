/* SPDX-License-Identifier: GPL-3.0-only */
/**
 * IR0 Kernel — Core system software
 * Copyright (C) 2026  Iván Rodriguez
 *
 * File: random.c
 * Description: The random number generator behind getrandom(2), /dev/random,
 *              /dev/urandom and the kernel's own users.
 *
 * As on Linux, entropy sources are hashed into an input pool (BLAKE2s),
 * the pool seeds a ChaCha20 key, and every request gets a key stream of its
 * own: the first block of the generator's stream replaces the key, so a key
 * read later from memory says nothing about bytes already given out.
 *
 * random_init() seeds it before the first process, from the CPU's random
 * instructions when it has them and from the jitter of its counter, so
 * nobody ever waits for entropy.
 */

#include <config.h>
#include <linux/random.h>
#include <ir0/capability.h>
#include <ir0/clock.h>
#include <ir0/copy_user.h>
#include <ir0/cpu.h>
#include <ir0/crypto.h>
#include <ir0/errno.h>
#include <ir0/file.h>
#include <ir0/paging.h>
#include <ir0/process.h>
#include <ir0/random.h>
#include <ir0/rtc.h>
#include <ir0/sched.h>
#include <ir0/signals.h>
#include <ir0/spinlock.h>
#include <string.h>

#define POOL_BITS		256
#define CRNG_RESEED_MS		60000U
#define JITTER_SAMPLES		1024
#define FAST_POOL_INTERRUPTS	64U
#define MAX_RW_COUNT		(INT32_MAX & ~(PAGE_SIZE_4KB - 1))

/* What interrupts left on one CPU; only its interrupt handlers touch it. */
struct fast_pool
{
	uint64_t pool[2];
	unsigned int count;
};

/*
 * A leaf that any context may take, interrupts included: every use of the
 * pool and of the key is under it.
 */
static ir0_spinlock_t random_lock = IR0_SPINLOCK_INIT(IR0_LOCK_RANDOM);
static struct blake2s_state input_pool;
static uint8_t crng_key[CHACHA_KEY_SIZE];
static uint64_t crng_birth_ms;

static struct fast_pool fast_pools[NR_CPUS];

/* Linux mix_pool_bytes(). */
static void mix_pool_bytes(const void *buf, size_t len)
{
	unsigned long flags = ir0_spin_lock_irqsave(&random_lock);

	blake2s_update(&input_pool, buf, len);
	ir0_spin_unlock_irqrestore(&random_lock, flags);
}

/*
 * Turn the pool into a new key. The pool continues from a hash of itself,
 * so neither the key nor the pool gives the other away. random_lock held.
 */
static void crng_reseed_locked(void)
{
	struct blake2s_state hash;
	uint8_t seed[BLAKE2S_HASH_SIZE];
	uint8_t next[BLAKE2S_HASH_SIZE];
	struct
	{
		uint64_t cpu[4];
		uint64_t counter;
	} block;
	size_t i;

	for (i = 0; i < sizeof(block.cpu) / sizeof(block.cpu[0]); i++)
	{
		if (!cpu_random_seed(&block.cpu[i]))
			block.cpu[i] = timer_read();
	}
	blake2s_final(&input_pool, seed);

	block.counter = 0;
	blake2s_init(&hash, seed, sizeof(seed));
	blake2s_update(&hash, &block, sizeof(block));
	blake2s_final(&hash, next);
	blake2s_init(&input_pool, next, sizeof(next));

	block.counter = 1;
	blake2s_init(&hash, seed, sizeof(seed));
	blake2s_update(&hash, &block, sizeof(block));
	blake2s_final(&hash, crng_key);

	memzero_explicit(seed, sizeof(seed));
	memzero_explicit(next, sizeof(next));
	memzero_explicit(&block, sizeof(block));
}

static void crng_reseed(void)
{
	uint64_t now = clock_get_uptime_milliseconds();
	unsigned long flags = ir0_spin_lock_irqsave(&random_lock);

	crng_reseed_locked();
	crng_birth_ms = now;
	ir0_spin_unlock_irqrestore(&random_lock, flags);
}

/* A key stream for one request. */
static void crng_make_state(uint32_t state[CHACHA_STATE_WORDS])
{
	uint64_t now = clock_get_uptime_milliseconds();
	uint8_t block[CHACHA_BLOCK_SIZE];
	unsigned long flags = ir0_spin_lock_irqsave(&random_lock);

	if (now - crng_birth_ms >= CRNG_RESEED_MS && now > crng_birth_ms)
	{
		crng_reseed_locked();
		crng_birth_ms = now;
	}
	chacha_init(state, crng_key);
	chacha20_block(state, block);
	memcpy(crng_key, block, sizeof(crng_key));
	ir0_spin_unlock_irqrestore(&random_lock, flags);

	chacha_init(state, block + CHACHA_KEY_SIZE);
	memzero_explicit(block, sizeof(block));
}

void get_random_bytes(void *buf, size_t len)
{
	uint32_t state[CHACHA_STATE_WORDS];
	uint8_t block[CHACHA_BLOCK_SIZE];
	uint8_t *out = buf;

	crng_make_state(state);
	while (len)
	{
		size_t n = len < sizeof(block) ? len : sizeof(block);

		chacha20_block(state, block);
		memcpy(out, block, n);
		out += n;
		len -= n;
	}
	memzero_explicit(block, sizeof(block));
	memzero_explicit(state, sizeof(state));
}

uint32_t get_random_u32(void)
{
	uint32_t v;

	get_random_bytes(&v, sizeof(v));
	return v;
}

/* get_random_bytes() to user memory: the bytes that got there, or -EFAULT. */
static int64_t get_random_bytes_user(void *buf, size_t len)
{
	uint32_t state[CHACHA_STATE_WORDS];
	uint8_t block[CHACHA_BLOCK_SIZE];
	size_t done = 0;
	int64_t ret;

	if (len == 0)
		return 0;
	if (len > MAX_RW_COUNT)
		len = MAX_RW_COUNT;
	crng_make_state(state);
	for (;;)
	{
		size_t n = len - done;

		if (n > sizeof(block))
			n = sizeof(block);
		chacha20_block(state, block);
		if (copy_to_user((uint8_t *)buf + done, block, n) != 0)
			break;
		done += n;
		if (done == len)
			break;
		if (done % PAGE_SIZE_4KB == 0)
		{
			if (signal_pending(process_get_current()))
				break;
			cond_resched();
		}
	}
	ret = done ? (int64_t)done : -EFAULT;
	memzero_explicit(block, sizeof(block));
	memzero_explicit(state, sizeof(state));
	return ret;
}

void add_device_randomness(const void *buf, size_t len)
{
	uint64_t now = timer_read();
	unsigned long flags = ir0_spin_lock_irqsave(&random_lock);

	blake2s_update(&input_pool, &now, sizeof(now));
	blake2s_update(&input_pool, buf, len);
	ir0_spin_unlock_irqrestore(&random_lock, flags);
}

void add_interrupt_randomness(uint32_t irq)
{
	struct fast_pool *fast = &fast_pools[cpu_id()];
	uint64_t a = fast->pool[0] ^ timer_read();
	uint64_t b = fast->pool[1] ^ irq;

	/* Cheap and only to keep the bits: the pool's hash does the mixing. */
	a += b;
	b = (b << 13 | b >> 51) ^ a;
	a = a << 32 | a >> 32;
	a += b;
	b = (b << 17 | b >> 47) ^ a;
	fast->pool[0] = a;
	fast->pool[1] = b;
	if (++fast->count < FAST_POOL_INTERRUPTS)
		return;
	fast->count = 0;
	add_device_randomness(fast->pool, sizeof(fast->pool));
}

/*
 * The counter before and after a hash of everything so far: cache misses,
 * interrupts of the host and bus traffic move it by different amounts
 * (Linux try_to_generate_entropy()).
 */
static void random_mix_jitter(void)
{
	uint64_t sample[BLAKE2S_BLOCK_SIZE / sizeof(uint64_t)] = { 0 };
	int i;

	for (i = 0; i < JITTER_SAMPLES; i++)
	{
		sample[i % (BLAKE2S_BLOCK_SIZE / sizeof(uint64_t))] ^=
			timer_read();
		mix_pool_bytes(sample, sizeof(sample));
	}
}

void random_init(void)
{
	uint64_t words[POOL_BITS / 64];
	rtc_time_t rtc;
	unsigned long flags;
	size_t i;

	flags = ir0_spin_lock_irqsave(&random_lock);
	blake2s_init(&input_pool, NULL, 0);
	ir0_spin_unlock_irqrestore(&random_lock, flags);
	for (i = 0; i < sizeof(words) / sizeof(words[0]); i++)
	{
		if (!cpu_random_seed(&words[i]))
			words[i] = timer_read();
	}
	add_device_randomness(words, sizeof(words));
	memzero_explicit(words, sizeof(words));
	if (rtc_read_time(&rtc) == 0)
		add_device_randomness(&rtc, sizeof(rtc));
	random_mix_jitter();
	crng_reseed();
}

int64_t sys_getrandom(void *buf, size_t buflen, unsigned int flags)
{
	if (flags & ~(unsigned int)(GRND_NONBLOCK | GRND_RANDOM | GRND_INSECURE))
		return -EINVAL;
	if ((flags & (GRND_INSECURE | GRND_RANDOM)) ==
	    (GRND_INSECURE | GRND_RANDOM))
		return -EINVAL;
	return get_random_bytes_user(buf, buflen);
}

static int64_t random_read(struct file *f, void *buf, size_t count)
{
	(void)f;
	return get_random_bytes_user(buf, count);
}

/* Anyone may write: it only adds to the pool, and credits nothing. */
static int64_t random_write(struct file *f, const void *buf, size_t count)
{
	uint8_t block[BLAKE2S_BLOCK_SIZE];
	size_t done = 0;

	(void)f;
	while (done < count)
	{
		size_t n = count - done;

		if (n > sizeof(block))
			n = sizeof(block);
		if (copy_from_user(block, (const uint8_t *)buf + done, n) != 0)
			break;
		add_device_randomness(block, n);
		done += n;
		if (done % PAGE_SIZE_4KB == 0 && done < count)
		{
			if (signal_pending(process_get_current()))
				break;
			cond_resched();
		}
	}
	memzero_explicit(block, sizeof(block));
	return done || !count ? (int64_t)done : -EFAULT;
}

/* The entropy count is always full: the generator was seeded at boot. */
static int64_t random_ioctl(struct file *f, uint32_t request, void *arg)
{
	int head[2];
	int bits = POOL_BITS;
	int64_t ret;

	switch (request)
	{
	case RNDGETENTCNT:
		return copy_to_user(arg, &bits, sizeof(bits)) ? -EFAULT : 0;
	case RNDADDTOENTCNT:
		if (!capable(CAP_SYS_ADMIN))
			return -EPERM;
		if (copy_from_user(&bits, arg, sizeof(bits)) != 0)
			return -EFAULT;
		return bits < 0 ? -EINVAL : 0;
	case RNDADDENTROPY:
		if (!capable(CAP_SYS_ADMIN))
			return -EPERM;
		if (copy_from_user(head, arg, sizeof(head)) != 0)
			return -EFAULT;
		if (head[0] < 0 || head[1] < 0)
			return -EINVAL;
		ret = random_write(f, (const uint8_t *)arg + sizeof(head),
				   (size_t)head[1]);
		if (ret < 0)
			return ret;
		return ret == head[1] ? 0 : -EFAULT;
	case RNDZAPENTCNT:
	case RNDCLEARPOOL:
		return capable(CAP_SYS_ADMIN) ? 0 : -EPERM;
	case RNDRESEEDCRNG:
		if (!capable(CAP_SYS_ADMIN))
			return -EPERM;
		crng_reseed();
		return 0;
	default:
		return -EINVAL;
	}
}

const struct file_operations random_fops = {
	.type = FILE_DEVFS,
	.name = "random",
	.read = random_read,
	.write = random_write,
	.ioctl = random_ioctl,
	.llseek = noop_llseek,
};
