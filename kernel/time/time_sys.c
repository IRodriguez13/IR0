/**
 * IR0 Kernel — Core system software
 * Copyright (C) 2026  Iván Rodriguez
 *
 * This file is part of the IR0 Operating System.
 * Distributed under the terms of the GNU General Public License v3.0.
 * See the LICENSE file in the project root for full license information.
 *
 * File: time_sys.c
 * Description: time syscalls (gettimeofday, clock_gettime, setitimer)
 */

/* SPDX-License-Identifier: GPL-3.0-only */

#include <kernel/time/time_syscalls.h>
#include <fs/syscalls_glue.h>
#include <kernel/entry/syscalls.h>
#include <ir0/process.h>
#include <ir0/errno.h>
#include <ir0/clock.h>
#include <ir0/clock_wait.h>
#include <ir0/copy_user.h>
#include <ir0/signals.h>
#include <ir0/time.h>
#include <ir0/timekeeping.h>
#include <ir0/capability.h>
#include <linux/capability.h>
#include <string.h>
#include <linux/resource.h>
#include <linux/times.h>

extern process_t *process_list;

static uint64_t timeval_to_ms(const struct timeval *tv)
{
	uint64_t ms;

	if (!tv || (tv->tv_sec == 0 && tv->tv_usec == 0))
		return 0;
	if (tv->tv_sec < 0 || tv->tv_usec < 0)
		return 0;
	ms = (uint64_t)tv->tv_sec * 1000UL;
	ms += (uint64_t)tv->tv_usec / 1000UL;
	if (ms == 0 && (tv->tv_sec > 0 || tv->tv_usec > 0))
		ms = 1; /* sub-ms → one tick */
	return ms;
}

static void ms_to_timeval(uint64_t ms, struct timeval *tv)
{
	if (!tv)
		return;
	tv->tv_sec = (time_t)(ms / 1000UL);
	tv->tv_usec = (suseconds_t)((ms % 1000UL) * 1000UL);
}

/* The CPU-time timer @which selects (ITIMER_VIRTUAL or ITIMER_PROF). */
static void itimer_cpu_slots(process_t *p, int which, uint64_t **value,
			     uint64_t **interval)
{
	if (which == ITIMER_VIRTUAL)
	{
		*value = &p->it_virt_value_ms;
		*interval = &p->it_virt_interval_ms;
	}
	else
	{
		*value = &p->it_prof_value_ms;
		*interval = &p->it_prof_interval_ms;
	}
}

static uint64_t timeval_to_ns(const struct timeval *tv)
{
	return (uint64_t)tv->tv_sec * NSEC_PER_SEC +
	       (uint64_t)tv->tv_usec * NSEC_PER_USEC;
}

/* Rounded up to whole microseconds, so a running timer never reads 0. */
static void ns_to_timeval(uint64_t ns, struct timeval *tv)
{
	ns += NSEC_PER_USEC - 1;
	tv->tv_sec = (time_t)(ns / NSEC_PER_SEC);
	tv->tv_usec = (suseconds_t)(ns % NSEC_PER_SEC / NSEC_PER_USEC);
}

static void itimer_fill_old(process_t *p, struct itimerval *old)
{
	uint64_t now = ktime_get_ns();
	uint64_t rem = 0;

	memset(old, 0, sizeof(*old));
	if (timer_pending(&p->it_real_timer))
		rem = p->it_real_timer.expires > now ?
		      p->it_real_timer.expires - now : 1;
	ns_to_timeval(rem, &old->it_value);
	ns_to_timeval(p->it_real_interval_ns, &old->it_interval);
}

/*
 * ITIMER_REAL expired (Linux it_real_fn()): SIGALRM, and a periodic timer
 * re-arms one interval after its last expiry, skipping intervals already
 * past. Standard signals coalesce: one pending SIGALRM stands for every
 * expiry until it is delivered; a running handler blocks it (unless
 * SA_NODEFER), so the next one waits for rt_sigreturn.
 */
static void itimer_real_fire(struct timer_list *timer)
{
	process_t *p = from_timer(p, timer, it_real_timer);
	uint64_t interval = p->it_real_interval_ns;

	if (interval != 0)
	{
		uint64_t now = ktime_get_ns();
		uint64_t next = timer->expires + interval;

		if (next <= now)
			next += ((now - next) / interval + 1) * interval;
		mod_timer(timer, next);
	}
	if (!(signal_pending_set(p) & SIGNAL_MASK(SIGALRM)))
		(void)send_signal((int)p->task.pid, SIGALRM);
}

/* Arm ITIMER_REAL of @p @value ns from now, or disarm it for 0. */
void itimer_real_set(process_t *p, uint64_t value, uint64_t interval)
{
	if (value == 0)
	{
		(void)del_timer_sync(&p->it_real_timer);
		p->it_real_interval_ns = 0;
		return;
	}
	if (!timer_pending(&p->it_real_timer))
		timer_setup(&p->it_real_timer, itimer_real_fire);
	p->it_real_interval_ns = interval;
	mod_timer(&p->it_real_timer, ktime_get_ns() + value);
}

static void itimer_cpu_charge(process_t *p, uint64_t *value,
			      uint64_t interval, int sig, uint64_t ticks)
{
	const uint64_t spent = ticks * (TICK_NSEC / NSEC_PER_MSEC);

	if (*value == 0)
		return;
	if (*value > spent)
	{
		*value -= spent;
		return;
	}
	*value = interval;
	if (!(signal_pending_set(p) & SIGNAL_MASK(sig)))
		(void)send_signal((int)p->task.pid, sig);
}

/*
 * process_itimer_cpu_tick - Charge @ticks of @p's CPU time to its
 * ITIMER_PROF, and to its ITIMER_VIRTUAL when @user_tick says the tick
 * interrupted userspace (Linux account_process_tick()).
 */
void process_itimer_cpu_tick(process_t *p, int user_tick, uint64_t ticks)
{
	if (!p)
		return;
	if (user_tick)
		itimer_cpu_charge(p, &p->it_virt_value_ms,
				  p->it_virt_interval_ms, SIGVTALRM, ticks);
	itimer_cpu_charge(p, &p->it_prof_value_ms, p->it_prof_interval_ms,
			  SIGPROF, ticks);
}

int64_t sys_gettimeofday(struct timeval *tv, void *tz)
{
	uint64_t now = ktime_get_real_ns();
	struct timeval ktv;

	ktv.tv_sec = (time_t)(now / NSEC_PER_SEC);
	ktv.tv_usec = (suseconds_t)(now % NSEC_PER_SEC / NSEC_PER_USEC);
	/* Linux: either pointer may be NULL; each one given is written. */
	if (tv && copy_to_user(tv, &ktv, sizeof(ktv)) != 0)
		return -EFAULT;
	if (tz)
	{
		/* struct timezone: IR0 keeps UTC, no DST (sys_tz is zero). */
		int ktz[2] = { 0, 0 };

		if (copy_to_user(tz, ktz, sizeof(ktz)) != 0)
			return -EFAULT;
	}
	return 0;
}

/*
 * CPU time in ns: the tick charges whole ticks to the running task
 * (utime or stime). A process clock sums the whole thread group of @self,
 * a thread clock only @self; @user_only reads CPUCLOCK_VIRT (utime), else
 * PROF/SCHED (utime + stime). Registry lock held.
 */
static uint64_t cputime_ns(const process_t *self, int whole_group, int user_only)
{
	const process_t *p;
	uint64_t ticks = 0;

	if (!whole_group)
		return jiffies_to_nsecs(self->utime + (user_only ? 0 : self->stime));
	for (p = process_list; p; p = p->next)
	{
		if (p->tgid == self->tgid)
			ticks += p->utime + (user_only ? 0 : p->stime);
	}
	return jiffies_to_nsecs(ticks);
}

/* Linux CPU-time clockids (include/linux/posix-timers_types.h). */
#define CPUCLOCK_PERTHREAD_MASK 4
#define CPUCLOCK_CLOCK_MASK     3
#define CPUCLOCK_VIRT           1
#define CPUCLOCK_MAX            3

/*
 * cpu_clock_ns - Read CPU-time clock @clock_id into *@ns: the static
 * CLOCK_PROCESS_CPUTIME_ID and CLOCK_THREAD_CPUTIME_ID, or a clockid from
 * clock_getcpuclockid(3)/pthread_getcpuclockid(3), (~pid << 3) | per-thread
 * bit | clock, pid 0 meaning the caller. As Linux pid_for_clock(), a
 * thread clock must name a thread of the caller's group. Returns 0, or
 * -EINVAL when @clock_id is no CPU clock or its task does not exist.
 */
static int cpu_clock_ns(int clock_id, uint64_t *ns)
{
	const process_t *task = process_get_current();
	int whole_group = clock_id == CLOCK_PROCESS_CPUTIME_ID;
	int user_only = 0;
	uint64_t flags;
	pid_t pid = 0;
	int ret = 0;

	if (clock_id != CLOCK_PROCESS_CPUTIME_ID &&
	    clock_id != CLOCK_THREAD_CPUTIME_ID)
	{
		if (clock_id >= 0 ||
		    (clock_id & CPUCLOCK_CLOCK_MASK) >= CPUCLOCK_MAX)
			return -EINVAL;
		whole_group = !(clock_id & CPUCLOCK_PERTHREAD_MASK);
		user_only = (clock_id & CPUCLOCK_CLOCK_MASK) == CPUCLOCK_VIRT;
		pid = (pid_t)~(clock_id >> 3);
	}
	flags = process_registry_lock();
	if (pid != 0)
		task = find_task_by_vpid(pid);
	if (!task ||
	    (!whole_group && task->tgid != process_get_current()->tgid))
		ret = -EINVAL;
	else
		*ns = cputime_ns(task, whole_group, user_only);
	process_registry_unlock(flags);
	return ret;
}

/*
 * What the thread group used, and its reaped children; times in ticks.
 */
struct group_cputime
{
	uint64_t utime;
	uint64_t stime;
	uint64_t cutime;
	uint64_t cstime;
	uint64_t nvcsw;
	uint64_t nivcsw;
	uint64_t min_flt;
	uint64_t maj_flt;
	uint64_t cmin_flt;
	uint64_t cmaj_flt;
};

static void group_cputime(const process_t *self, struct group_cputime *t)
{
	const process_t *p;
	uint64_t flags;

	memset(t, 0, sizeof(*t));
	flags = process_registry_lock();
	for (p = process_list; p; p = p->next)
	{
		if (p->tgid != self->tgid)
			continue;
		t->utime += p->utime;
		t->stime += p->stime;
		t->cutime += p->cutime;
		t->cstime += p->cstime;
		t->nvcsw += p->nvcsw;
		t->nivcsw += p->nivcsw;
		t->min_flt += p->min_flt;
		t->maj_flt += p->maj_flt;
		t->cmin_flt += p->cmin_flt;
		t->cmaj_flt += p->cmaj_flt;
	}
	process_registry_unlock(flags);
}

/* times(2): clock_t in USER_HZ; returns clock ticks since boot. */
int64_t sys_times(struct tms *buf)
{
	struct group_cputime t;
	struct tms kt;

	if (!process_get_current())
		return -ESRCH;
	if (buf)
	{
		group_cputime(process_get_current(), &t);
		kt.tms_utime = (long)jiffies_to_clock_t(t.utime);
		kt.tms_stime = (long)jiffies_to_clock_t(t.stime);
		kt.tms_cutime = (long)jiffies_to_clock_t(t.cutime);
		kt.tms_cstime = (long)jiffies_to_clock_t(t.cstime);
		if (copy_to_user(buf, &kt, sizeof(kt)) != 0)
			return -EFAULT;
	}
	return (int64_t)jiffies_to_clock_t(clock_get_tick_count());
}

static void ticks_to_timeval(uint64_t ticks, struct __kernel_old_timeval *tv)
{
	uint64_t us = jiffies_to_usecs(ticks);

	tv->tv_sec = (long)(us / 1000000ULL);
	tv->tv_usec = (long)(us % 1000000ULL);
}

/*
 * getrusage(2): CPU times, faults and context switches. The memory and
 * block I/O fields are not tracked and read 0.
 */
int64_t sys_getrusage(int who, struct rusage *ru)
{
	struct group_cputime t;
	struct rusage kr;

	if (!process_get_current())
		return -ESRCH;
	memset(&kr, 0, sizeof(kr));
	group_cputime(process_get_current(), &t);
	switch (who)
	{
	case RUSAGE_SELF:
		ticks_to_timeval(t.utime, &kr.ru_utime);
		ticks_to_timeval(t.stime, &kr.ru_stime);
		kr.ru_nvcsw = (long)t.nvcsw;
		kr.ru_nivcsw = (long)t.nivcsw;
		kr.ru_minflt = (long)t.min_flt;
		kr.ru_majflt = (long)t.maj_flt;
		break;
	case RUSAGE_THREAD:
		ticks_to_timeval(process_get_current()->utime, &kr.ru_utime);
		ticks_to_timeval(process_get_current()->stime, &kr.ru_stime);
		kr.ru_nvcsw = (long)process_get_current()->nvcsw;
		kr.ru_nivcsw = (long)process_get_current()->nivcsw;
		kr.ru_minflt = (long)process_get_current()->min_flt;
		kr.ru_majflt = (long)process_get_current()->maj_flt;
		break;
	case RUSAGE_CHILDREN:
		ticks_to_timeval(t.cutime, &kr.ru_utime);
		ticks_to_timeval(t.cstime, &kr.ru_stime);
		kr.ru_minflt = (long)t.cmin_flt;
		kr.ru_majflt = (long)t.cmaj_flt;
		break;
	default:
		return -EINVAL;
	}
	if (copy_to_user(ru, &kr, sizeof(kr)) != 0)
		return -EFAULT;
	return 0;
}

/*
 * The ns value of clock @clock_id: the timekeeping clocks (BOOTTIME is
 * MONOTONIC, as nothing suspends; MONOTONIC_RAW too, as nothing slews
 * time) or a CPU-time clock. *@res gets its resolution. 0 or -EINVAL.
 */
static int clock_read_ns(int clock_id, uint64_t *ns, uint64_t *res)
{
	*res = ktime_get_resolution_ns();
	switch (clock_id)
	{
	case CLOCK_REALTIME:
		*ns = ktime_get_real_ns();
		return 0;
	case CLOCK_MONOTONIC:
	case CLOCK_MONOTONIC_RAW:
	case CLOCK_BOOTTIME:
		*ns = ktime_get_ns();
		return 0;
	case CLOCK_REALTIME_COARSE:
		*res = TICK_NSEC;
		*ns = ktime_get_coarse_real_ns();
		return 0;
	case CLOCK_MONOTONIC_COARSE:
		*res = TICK_NSEC;
		*ns = ktime_get_coarse_ns();
		return 0;
	default:
		*res = TICK_NSEC;
		return cpu_clock_ns(clock_id, ns);
	}
}

static void ns_to_timespec(uint64_t ns, struct timespec *ts)
{
	ts->tv_sec = (time_t)(ns / NSEC_PER_SEC);
	ts->tv_nsec = (long)(ns % NSEC_PER_SEC);
}

int64_t sys_clock_gettime(int clock_id, struct timespec *tp)
{
	struct timespec kts;
	uint64_t res;
	uint64_t ns;

	/* Linux: an unknown clock is EINVAL before @tp is looked at. */
	if (clock_read_ns(clock_id, &ns, &res) != 0)
		return -EINVAL;
	ns_to_timespec(ns, &kts);
	if (!tp || copy_to_user(tp, &kts, sizeof(kts)) != 0)
		return -EFAULT;
	return 0;
}

/* clock_getres(2): an unknown clock is EINVAL; a NULL @res is allowed. */
int64_t sys_clock_getres(int clock_id, struct timespec *res)
{
	struct timespec kres;
	uint64_t step;
	uint64_t ns;

	if (clock_read_ns(clock_id, &ns, &step) != 0)
		return -EINVAL;
	if (!res)
		return 0;
	ns_to_timespec(step, &kres);
	if (copy_to_user(res, &kres, sizeof(kres)) != 0)
		return -EFAULT;
	return 0;
}

/*
 * Step CLOCK_REALTIME to @ts (Linux do_settimeofday64()): CAP_SYS_TIME,
 * a normalized time. Monotonic time and every timer on it are unaffected.
 */
static int64_t settime_realtime(const struct timespec *ts)
{
	if (!capable(CAP_SYS_TIME))
		return -EPERM;
	if (ts->tv_sec < 0 || ts->tv_nsec < 0 || ts->tv_nsec >= (long)NSEC_PER_SEC)
		return -EINVAL;
	timekeeping_set_real_ns((uint64_t)ts->tv_sec * NSEC_PER_SEC +
				(uint64_t)ts->tv_nsec);
	return 0;
}

/* clock_settime(2): only CLOCK_REALTIME can be set; others are EINVAL. */
int64_t sys_clock_settime(int clock_id, const struct timespec *tp)
{
	struct timespec kts;

	if (clock_id != CLOCK_REALTIME)
		return -EINVAL;
	if (!tp || copy_from_user(&kts, tp, sizeof(kts)) != 0)
		return -EFAULT;
	return settime_realtime(&kts);
}

/*
 * settimeofday(2): @tv steps the clock; @tz, the kernel timezone, is
 * accepted and ignored (IR0 keeps UTC, as gettimeofday reports).
 */
int64_t sys_settimeofday(const struct timeval *tv, const void *tz)
{
	struct timeval ktv;
	struct timespec kts;
	int ktz[2];

	if (tz && copy_from_user(ktz, tz, sizeof(ktz)) != 0)
		return -EFAULT;
	if (!tv)
		return tz && !capable(CAP_SYS_TIME) ? -EPERM : 0;
	if (copy_from_user(&ktv, tv, sizeof(ktv)) != 0)
		return -EFAULT;
	if (ktv.tv_usec < 0 || ktv.tv_usec >= (long)USEC_PER_SEC)
		return -EINVAL;
	kts.tv_sec = ktv.tv_sec;
	kts.tv_nsec = (long)ktv.tv_usec * (long)NSEC_PER_USEC;
	return settime_realtime(&kts);
}

/*
 * Linux clock_nanosleep(): REALTIME, MONOTONIC and BOOTTIME (which is
 * MONOTONIC here) can be slept on; the other known clocks have no nsleep
 * (EOPNOTSUPP) and any other id is EINVAL. Sets *@realtime for REALTIME.
 */
static int nsleep_clock(int clock_id, int *realtime)
{
	switch (clock_id)
	{
	case CLOCK_REALTIME:
		*realtime = 1;
		return 0;
	case CLOCK_MONOTONIC:
	case CLOCK_BOOTTIME:
		*realtime = 0;
		return 0;
	case CLOCK_PROCESS_CPUTIME_ID:
	case CLOCK_THREAD_CPUTIME_ID:
	case CLOCK_MONOTONIC_RAW:
	case CLOCK_REALTIME_COARSE:
	case CLOCK_MONOTONIC_COARSE:
		return -EOPNOTSUPP;
	default:
		return -EINVAL;
	}
}

/*
 * sys_clock_nanosleep - Sleep on @clock_id until an interval passes or,
 * with TIMER_ABSTIME, until the clock reaches @req (clock_nanosleep(2)).
 * At clock-tick resolution (1 ms), rounded up. A caught signal ends a
 * relative sleep with EINTR and the unslept time in @rem (signal(7): it
 * is never restarted); an absolute sleep leaves @rem alone and restarts
 * when no handler runs, as on Linux.
 */
int64_t sys_clock_nanosleep(int clock_id, int flags,
			    const struct timespec *req, struct timespec *rem)
{
	int absolute = (flags & TIMER_ABSTIME) != 0;
	struct timespec kreq;
	struct timespec krem;
	uint64_t deadline;
	uint64_t now;
	int realtime;
	int ret;

	if (!process_get_current())
		return -ESRCH;
	ret = nsleep_clock(clock_id, &realtime);
	if (ret)
		return ret;
	if (copy_from_user(&kreq, req, sizeof(kreq)) != 0)
		return -EFAULT;
	ret = ir0_clock_deadline_ms(&kreq, absolute, realtime, &deadline);
	if (ret)
		return ret;

	ret = ir0_clock_wait_block_until(deadline);
	if (ret != -EINTR)
		return ret;
	if (absolute)
		return -ERESTARTNOHAND;
	if (rem)
	{
		now = clock_get_uptime_milliseconds();
		now = deadline > now ? deadline - now : 0;
		krem.tv_sec = (time_t)(now / 1000);
		krem.tv_nsec = (long)(now % 1000) * 1000000L;
		if (copy_to_user(rem, &krem, sizeof(krem)) != 0)
			return -EFAULT;
	}
	return -EINTR;
}

/**
 * sys_nanosleep - Sleep for an interval: Linux nanosleep(2) is a relative
 * clock_nanosleep(2) on CLOCK_MONOTONIC.
 */
int64_t sys_nanosleep(const struct timespec *req, struct timespec *rem)
{
	return sys_clock_nanosleep(CLOCK_MONOTONIC, 0, req, rem);
}

int64_t sys_getitimer(int which, struct itimerval *curr_value)
{
	struct itimerval old;

	if (!process_get_current())
		return -ESRCH;
	if (which < ITIMER_REAL || which > ITIMER_PROF)
		return -EINVAL;
	if (!curr_value)
		return -EFAULT;

	itimer_fill_old(process_get_current(), &old);
	if (which != ITIMER_REAL)
	{
		uint64_t *value;
		uint64_t *interval;

		itimer_cpu_slots(process_get_current(), which, &value, &interval);
		ms_to_timeval(*value, &old.it_value);
		ms_to_timeval(*interval, &old.it_interval);
	}
	if (copy_to_user(curr_value, &old, sizeof(old)) != 0)
		return -EFAULT;
	return 0;
}

int64_t sys_setitimer(int which, const struct itimerval *new_value,
		      struct itimerval *old_value)
{
	struct itimerval kval;
	struct itimerval old;
	uint64_t value_ms;
	uint64_t interval_ms;

	if (!process_get_current())
		return -ESRCH;
	if (which < ITIMER_REAL || which > ITIMER_PROF)
		return -EINVAL;

	itimer_fill_old(process_get_current(), &old);
	if (which != ITIMER_REAL)
	{
		uint64_t *value;
		uint64_t *interval;

		itimer_cpu_slots(process_get_current(), which, &value, &interval);
		ms_to_timeval(*value, &old.it_value);
		ms_to_timeval(*interval, &old.it_interval);
	}

	if (old_value)
	{
		if (copy_to_user(old_value, &old, sizeof(old)) != 0)
			return -EFAULT;
	}

	if (!new_value)
		return 0;

	if (copy_from_user(&kval, new_value, sizeof(kval)) != 0)
		return -EFAULT;

	if (kval.it_value.tv_usec >= 1000000 || kval.it_value.tv_usec < 0 ||
	    kval.it_interval.tv_usec >= 1000000 || kval.it_interval.tv_usec < 0 ||
	    kval.it_value.tv_sec < 0 || kval.it_interval.tv_sec < 0)
		return -EINVAL;

	value_ms = timeval_to_ms(&kval.it_value);
	interval_ms = timeval_to_ms(&kval.it_interval);

	if (which != ITIMER_REAL)
	{
		uint64_t *value;
		uint64_t *interval;

		itimer_cpu_slots(process_get_current(), which, &value, &interval);
		/* The tick reads the interval when the value runs out. */
		*interval = value_ms ? interval_ms : 0;
		*value = value_ms;
		return 0;
	}

	itimer_real_set(process_get_current(), timeval_to_ns(&kval.it_value),
			timeval_to_ns(&kval.it_interval));
	return 0;
}

/*
 * alarm(2): one-shot ITIMER_REAL in whole seconds, the same timer as
 * setitimer(2). Returns the seconds the previous alarm had left, rounded
 * to nearest and never 0 for a running alarm (Linux alarm_setitimer()).
 */
int64_t sys_alarm(unsigned int seconds)
{
	struct itimerval old;
	unsigned int prev;

	if (!process_get_current())
		return -ESRCH;
	itimer_fill_old(process_get_current(), &old);
	prev = (unsigned int)old.it_value.tv_sec;
	if ((prev == 0 && old.it_value.tv_usec) || old.it_value.tv_usec >= 500000)
		prev++;
	itimer_real_set(process_get_current(), (uint64_t)seconds * NSEC_PER_SEC, 0);
	return (int64_t)prev;
}
