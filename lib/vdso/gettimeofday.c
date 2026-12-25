/* SPDX-License-Identifier: GPL-3.0-only */
/*
 * The clock reads of the vDSO (Linux lib/vdso/gettimeofday.c), the same on
 * every ISA. An ISA's vDSO file includes it after <asm/vdso/gettimeofday.h>,
 * which gives __arch_get_hw_counter(), vdso_read_barrier() and the system
 * call fallbacks.
 */

#include <ir0/abi/vdso_data.h>
#include <linux/time.h>

#define VDSO_NSEC_PER_SEC	1000000000ULL
#define VDSO_NSEC_PER_USEC	1000ULL

/* The [vvar] page, placed by the vDSO linker script. */
extern const struct vdso_data vdso_vvar __attribute__((visibility("hidden")));

static inline uint32_t vdso_read_seq(const struct vdso_data *vd)
{
	uint32_t seq;

	while ((seq = *(const volatile uint32_t *)&vd->seq) & 1)
		;
	vdso_read_barrier();
	return seq;
}

static inline int vdso_read_retry(const struct vdso_data *vd, uint32_t seq)
{
	vdso_read_barrier();
	return *(const volatile uint32_t *)&vd->seq != seq;
}

/* CLOCK_MONOTONIC, plus the offset of CLOCK_REALTIME if @real; -1: no counter. */
static int vdso_hres_ns(const struct vdso_data *vd, int real, uint64_t *ns)
{
	__extension__ typedef unsigned __int128 u128;
	uint64_t cycles;
	uint64_t delta;
	uint32_t seq;

	do
	{
		seq = vdso_read_seq(vd);
		if (vd->clock_mode == VDSO_CLOCKMODE_NONE)
			return -1;
		cycles = __arch_get_hw_counter(vd->clock_mode);
		delta = cycles - vd->cycle_last;
		if ((int64_t)delta < 0)
			delta = 0;
		*ns = vd->base_ns + (uint64_t)(((u128)delta * vd->mult) >> 32);
		if (real)
			*ns += (uint64_t)vd->real_offset_ns;
	} while (vdso_read_retry(vd, seq));
	return 0;
}

static uint64_t vdso_coarse_ns(const struct vdso_data *vd, int real)
{
	uint64_t ns;
	uint32_t seq;

	do
	{
		seq = vdso_read_seq(vd);
		ns = vd->coarse_ns;
		if (real)
			ns += (uint64_t)vd->real_offset_ns;
	} while (vdso_read_retry(vd, seq));
	return ns;
}

static int __cvdso_clock_gettime(__kernel_clockid_t clock, struct timespec *ts)
{
	const struct vdso_data *vd = &vdso_vvar;
	uint64_t ns;

	switch (clock)
	{
	case CLOCK_REALTIME:
	case CLOCK_MONOTONIC:
	case CLOCK_MONOTONIC_RAW:
	case CLOCK_BOOTTIME:
		if (vdso_hres_ns(vd, clock == CLOCK_REALTIME, &ns) != 0)
			return (int)clock_gettime_fallback(clock, ts);
		break;
	case CLOCK_REALTIME_COARSE:
	case CLOCK_MONOTONIC_COARSE:
		ns = vdso_coarse_ns(vd, clock == CLOCK_REALTIME_COARSE);
		break;
	default:
		return (int)clock_gettime_fallback(clock, ts);
	}
	ts->tv_sec = (long)(ns / VDSO_NSEC_PER_SEC);
	ts->tv_nsec = (long)(ns % VDSO_NSEC_PER_SEC);
	return 0;
}

static int __cvdso_gettimeofday(struct timeval *tv, struct timezone *tz)
{
	uint64_t ns;

	/* The kernel keeps the time zone. */
	if (tz || vdso_hres_ns(&vdso_vvar, 1, &ns) != 0)
		return (int)gettimeofday_fallback(tv, tz);
	if (tv)
	{
		tv->tv_sec = (long)(ns / VDSO_NSEC_PER_SEC);
		tv->tv_usec = (long)(ns % VDSO_NSEC_PER_SEC / VDSO_NSEC_PER_USEC);
	}
	return 0;
}

/* Not every ISA exports time() (Linux arm64 does not). */
static __attribute__((unused)) long __cvdso_time(long *t)
{
	long secs = (long)(vdso_coarse_ns(&vdso_vvar, 1) / VDSO_NSEC_PER_SEC);

	if (t)
		*t = secs;
	return secs;
}
