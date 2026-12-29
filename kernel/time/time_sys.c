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
#include <ir0/spinlock.h>
#include <ir0/time.h>
#include <ir0/timekeeping.h>
#include <ir0/time_user.h>
#include <ir0/capability.h>
#include <linux/capability.h>
#include <string.h>
#include <linux/resource.h>
#include <linux/times.h>

extern process_t *process_list;

/*
 * The CPU itimers of every process: the tick of any CPU charges a thread's
 * time to its group. A leaf; signals are sent with it dropped.
 */
static ir0_spinlock_t itimer_lock = IR0_SPINLOCK_INIT(IR0_LOCK_SUBSYS_INNER);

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

/* ITIMER_VIRTUAL or ITIMER_PROF of @p's process (Linux it[]). */
static struct cpu_itimer *itimer_cpu(process_t *p, int which)
{
	return &p->signal->it[which - ITIMER_VIRTUAL];
}

/* What @which of @p's process has left and reloads with. */
static void itimer_get(process_t *p, int which, struct itimerval *out)
{
	struct signal_struct *sig = p->signal;
	uint64_t value = 0;
	uint64_t interval;

	memset(out, 0, sizeof(*out));
	if (which == ITIMER_REAL)
	{
		uint64_t now = ktime_get_ns();

		if (timer_pending(&sig->real_timer))
			value = sig->real_timer.expires > now ?
				sig->real_timer.expires - now : 1;
		interval = sig->it_real_interval_ns;
	}
	else
	{
		unsigned long flags = ir0_spin_lock_irqsave(&itimer_lock);

		value = itimer_cpu(p, which)->value;
		interval = itimer_cpu(p, which)->interval;
		ir0_spin_unlock_irqrestore(&itimer_lock, flags);
	}
	ns_to_timeval(value, &out->it_value);
	ns_to_timeval(interval, &out->it_interval);
}

/*
 * ITIMER_REAL expired (Linux it_real_fn()): SIGALRM to the process. A
 * periodic timer runs again only once that signal is taken, so an ignored
 * or long-pending SIGALRM leaves it stopped.
 */
static void itimer_real_fire(struct timer_list *timer)
{
	struct signal_struct *sig = from_timer(sig, timer, real_timer);

	(void)send_signal((int)sig->itimer_tgid, SIGALRM);
}

/*
 * itimer_real_signal_taken - @p's process took a SIGALRM (Linux
 * dequeue_signal()): a periodic ITIMER_REAL that is not queued runs again
 * one interval after its last expiry, skipping intervals already past.
 */
void itimer_real_signal_taken(process_t *p)
{
	struct signal_struct *sig;
	uint64_t interval;
	uint64_t next;
	uint64_t now;

	if (!p || !(sig = p->signal))
		return;
	interval = sig->it_real_interval_ns;
	if (interval == 0 || timer_pending(&sig->real_timer))
		return;
	now = ktime_get_ns();
	next = sig->real_timer.expires + interval;
	if (next <= now)
		next += ((now - next) / interval + 1) * interval;
	mod_timer(&sig->real_timer, next);
}

/*
 * A new process's ITIMER_REAL (Linux copy_signal()): set up once, with the
 * signal_struct. A timer is never set up again while it may be queued or
 * running: that would cut it out of the timer queue behind its back.
 */
void itimer_signal_init(struct signal_struct *sig)
{
	timer_setup(&sig->real_timer, itimer_real_fire);
}

/* Arm ITIMER_REAL of @p's process @value ns from now, or disarm it for 0. */
static void itimer_real_set(process_t *p, uint64_t value, uint64_t interval)
{
	struct signal_struct *sig = p->signal;

	if (value == 0)
	{
		(void)del_timer_sync(&sig->real_timer);
		sig->it_real_interval_ns = 0;
		return;
	}
	sig->itimer_tgid = p->tgid;
	sig->it_real_interval_ns = interval;
	mod_timer(&sig->real_timer, ktime_get_ns() + value);
}

/* Charge @spent ns to @it; 1 when it ran out (and reloaded). */
static int itimer_cpu_charge(struct cpu_itimer *it, uint64_t spent)
{
	if (it->value == 0)
		return 0;
	if (it->value > spent)
	{
		it->value -= spent;
		return 0;
	}
	it->value = it->interval;
	return 1;
}

/*
 * RLIMIT_CPU of @p's process, that ran @secs (Linux check_process_timers()):
 * SIGXCPU at the soft limit and each second after it, by a limit that goes up;
 * SIGKILL at the hard one.
 */
static void rlimit_cpu_check(process_t *p, uint64_t secs)
{
	const uint64_t soft = READ_ONCE(p->rlimits[IR0_RLIMIT_CPU].rlim_cur);
	uint64_t flags;
	uint64_t hard;
	int sig = 0;

	/* -1, no limit, is more than any time. */
	if (secs < soft)
		return;
	flags = process_registry_lock();
	hard = p->rlimits[IR0_RLIMIT_CPU].rlim_max;
	if (secs >= hard)
		sig = SIGKILL;
	else if (p->rlimits[IR0_RLIMIT_CPU].rlim_cur == soft)
	{
		process_set_rlimit(p, IR0_RLIMIT_CPU, soft + 1, hard);
		sig = SIGXCPU;
	}
	process_registry_unlock(flags);
	if (sig)
		(void)send_signal((int)p->tgid, sig);
}

/*
 * process_itimer_cpu_tick - Charge @ticks of @p's CPU time to the
 * ITIMER_PROF of its process, and to its ITIMER_VIRTUAL when @user_tick
 * says the tick interrupted userspace (Linux account_group_*_time()), and
 * against its RLIMIT_CPU.
 * Every thread's time counts; the signal goes to the process.
 */
void process_itimer_cpu_tick(process_t *p, int user_tick, uint64_t ticks)
{
	const uint64_t spent = ticks * TICK_NSEC;
	unsigned long flags;
	uint64_t total;
	int virt = 0;
	int prof;

	if (!p || !p->signal)
		return;
	flags = ir0_spin_lock_irqsave(&itimer_lock);
	if (user_tick)
		virt = itimer_cpu_charge(itimer_cpu(p, ITIMER_VIRTUAL), spent);
	prof = itimer_cpu_charge(itimer_cpu(p, ITIMER_PROF), spent);
	total = p->signal->cputime_ns += spent;
	ir0_spin_unlock_irqrestore(&itimer_lock, flags);
	if (virt)
		(void)send_signal((int)p->tgid, SIGVTALRM);
	if (prof)
		(void)send_signal((int)p->tgid, SIGPROF);
	rlimit_cpu_check(p, total / NSEC_PER_SEC);
}

int64_t sys_gettimeofday(struct timeval *tv, void *tz)
{
	uint64_t now = ktime_get_real_ns();
	struct timeval ktv;

	ktv.tv_sec = (time_t)(now / NSEC_PER_SEC);
	ktv.tv_usec = (suseconds_t)(now % NSEC_PER_SEC / NSEC_PER_USEC);
	/* Linux: either pointer may be NULL; each one given is written. */
	if (tv && put_timeval(&ktv, tv) != 0)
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
 * Linux time(2), which only some ISAs' tables have: the seconds of
 * CLOCK_REALTIME, also stored at a non-NULL @tloc.
 */
int64_t sys_time(int64_t *tloc)
{
	int64_t now = (int64_t)(ktime_get_real_ns() / NSEC_PER_SEC);

	if (tloc && copy_longs_to_user(tloc, &now, 1) != 0)
		return -EFAULT;
	return now;
}

/*
 * CPU time in ns: the tick charges whole ticks to the running task
 * (utime or stime). A process clock sums the whole thread group of @self,
 * a thread clock only @self; @user_only reads CPUCLOCK_VIRT (utime), else
 * PROF/SCHED (utime + stime). Registry lock held.
 */
static uint64_t cputime_ns(const process_t *self, int whole_group, int user_only)
{
	struct task_usage used = self->used;

	if (whole_group)
		process_group_usage(self, &used, NULL);
	return jiffies_to_nsecs(used.utime + (user_only ? 0 : used.stime));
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

/* times(2): clock_t in USER_HZ; returns clock ticks since boot. */
int64_t sys_times(struct tms *buf)
{
	struct task_usage self;
	struct task_usage children;
	struct tms kt;
	uint64_t flags;

	if (!process_get_current())
		return -ESRCH;
	if (buf)
	{
		flags = process_registry_lock();
		process_group_usage(process_get_current(), &self, &children);
		process_registry_unlock(flags);
		kt.tms_utime = (long)jiffies_to_clock_t(self.utime);
		kt.tms_stime = (long)jiffies_to_clock_t(self.stime);
		kt.tms_cutime = (long)jiffies_to_clock_t(children.utime);
		kt.tms_cstime = (long)jiffies_to_clock_t(children.stime);
		if (copy_longs_to_user(buf, &kt, sizeof(kt) / sizeof(long)) != 0)
			return -EFAULT;
	}
	return (int64_t)jiffies_to_clock_t(clock_get_tick_count());
}

int64_t sys_getrusage(int who, struct rusage *ru)
{
	struct task_usage usage;
	struct rusage kr;
	uint64_t flags;

	if (!process_get_current())
		return -ESRCH;
	if (who != RUSAGE_SELF && who != RUSAGE_THREAD && who != RUSAGE_CHILDREN)
		return -EINVAL;
	usage = process_get_current()->used;
	flags = process_registry_lock();
	if (who == RUSAGE_SELF)
		process_group_usage(process_get_current(), &usage, NULL);
	else if (who == RUSAGE_CHILDREN)
		process_group_usage(process_get_current(), NULL, &usage);
	process_registry_unlock(flags);
	task_usage_to_rusage(&usage, &kr);
	if (copy_longs_to_user(ru, &kr, sizeof(kr) / sizeof(long)) != 0)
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
	if (!tp || put_timespec64(&kts, tp) != 0)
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
	if (put_timespec64(&kres, res) != 0)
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
	if (!tp || get_timespec64(&kts, tp) != 0)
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
	if (get_timeval(&ktv, tv) != 0)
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
 * A relative sleep until the deadline of @sleep, and what is left of it in
 * rem when a signal ends it. Without a handler it goes on from here.
 */
static int64_t nanosleep_until(const struct restart_block *sleep)
{
	struct timespec left;
	uint64_t now;
	int ret = ir0_clock_wait_block_until(sleep->deadline);

	if (ret != -EINTR)
		return ret;
	if (sleep->nanosleep.rem)
	{
		now = ktime_get_ns();
		now = sleep->deadline > now ? sleep->deadline - now : 0;
		left.tv_sec = (time_t)(now / NSEC_PER_SEC);
		left.tv_nsec = (long)(now % NSEC_PER_SEC);
		if (put_timespec(&left, sleep->nanosleep.rem,
				 sleep->nanosleep.time32) != 0)
			return -EFAULT;
	}
	return set_restart_block(sleep);
}

/*
 * sys_clock_nanosleep - Sleep on @clock_id until an interval passes or,
 * with TIMER_ABSTIME, until the clock reaches @req (clock_nanosleep(2)).
 * At clock-tick resolution (1 ms), rounded up. A caught signal ends a
 * relative sleep with EINTR and the unslept time in @rem; an absolute one
 * leaves @rem alone. Without a handler, after a stop say, both go on.
 */
int64_t sys_clock_nanosleep(int clock_id, int flags,
			    const struct timespec *req, struct timespec *rem)
{
	int absolute = (flags & TIMER_ABSTIME) != 0;
	struct restart_block sleep = {
		.fn = nanosleep_until,
		.nanosleep = { .rem = rem, .time32 = in_time32_syscall() },
	};
	struct timespec kreq;
	int realtime;
	int ret;

	if (!process_get_current())
		return -ESRCH;
	ret = nsleep_clock(clock_id, &realtime);
	if (ret)
		return ret;
	if (get_timespec64(&kreq, req) != 0)
		return -EFAULT;
	ret = ir0_clock_deadline_ns(&kreq, absolute, realtime, &sleep.deadline);
	if (ret)
		return ret;

	if (!absolute)
		return nanosleep_until(&sleep);
	ret = ir0_clock_wait_block_until(sleep.deadline);
	return ret == -EINTR ? -ERESTARTNOHAND : ret;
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
	process_t *self = process_get_current();
	struct itimerval old;

	if (!self)
		return -ESRCH;
	if (which < ITIMER_REAL || which > ITIMER_PROF)
		return -EINVAL;
	itimer_get(self, which, &old);
	if (put_itimerval(&old, curr_value) != 0)
		return -EFAULT;
	return 0;
}

int64_t sys_setitimer(int which, const struct itimerval *new_value,
		      struct itimerval *old_value)
{
	process_t *self = process_get_current();
	struct itimerval kval;
	struct itimerval old;
	uint64_t value;
	uint64_t interval;
	unsigned long flags;

	if (!self)
		return -ESRCH;
	if (which < ITIMER_REAL || which > ITIMER_PROF)
		return -EINVAL;
	itimer_get(self, which, &old);
	if (old_value && put_itimerval(&old, old_value) != 0)
		return -EFAULT;
	if (!new_value)
		return 0;
	if (get_itimerval(&kval, new_value) != 0)
		return -EFAULT;
	if (kval.it_value.tv_usec >= 1000000 || kval.it_value.tv_usec < 0 ||
	    kval.it_interval.tv_usec >= 1000000 || kval.it_interval.tv_usec < 0 ||
	    kval.it_value.tv_sec < 0 || kval.it_interval.tv_sec < 0)
		return -EINVAL;

	value = timeval_to_ns(&kval.it_value);
	interval = timeval_to_ns(&kval.it_interval);
	if (which == ITIMER_REAL)
	{
		itimer_real_set(self, value, interval);
		return 0;
	}
	flags = ir0_spin_lock_irqsave(&itimer_lock);
	/* The tick reads the interval when the value runs out. */
	itimer_cpu(self, which)->interval = value ? interval : 0;
	itimer_cpu(self, which)->value = value;
	ir0_spin_unlock_irqrestore(&itimer_lock, flags);
	return 0;
}

/*
 * alarm(2): one-shot ITIMER_REAL in whole seconds, the same timer as
 * setitimer(2). Returns the seconds the previous alarm had left, rounded
 * to nearest and never 0 for a running alarm (Linux alarm_setitimer()).
 */
int64_t sys_alarm(unsigned int seconds)
{
	process_t *self = process_get_current();
	struct itimerval old;
	unsigned int prev;

	if (!self)
		return -ESRCH;
	itimer_get(self, ITIMER_REAL, &old);
	prev = (unsigned int)old.it_value.tv_sec;
	if ((prev == 0 && old.it_value.tv_usec) || old.it_value.tv_usec >= 500000)
		prev++;
	itimer_real_set(self, (uint64_t)seconds * NSEC_PER_SEC, 0);
	return (int64_t)prev;
}
