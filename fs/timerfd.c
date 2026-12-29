/**
 * IR0 Kernel — Core system software
 * Copyright (C) 2026  Iván Rodriguez
 *
 * File: timerfd.c
 * Description: timerfd (Linux fs/timerfd.c) on kernel timers.
 */

/* SPDX-License-Identifier: GPL-3.0-only */

#include <ir0/timerfd.h>
#include <ir0/errno.h>
#include <ir0/kmem.h>
#include <ir0/spinlock.h>
#include <ir0/process.h>
#include <ir0/copy_user.h>
#include <ir0/time_user.h>
#include <ir0/fcntl.h>
#include <ir0/clock.h>
#include <ir0/time.h>
#include <ir0/cpu.h>
#include <string.h>
#include <ir0/file.h>
#include <ir0/poll.h>
#include <ir0/timer.h>
#include <ir0/timekeeping.h>

/*
 * One timer per timerfd_create() call, freed with its open
 * file (Linux struct timerfd_ctx): bounded by RLIMIT_NOFILE and memory. The
 * expiry is kept on the monotonic clock; a CLOCK_REALTIME timer converts
 * its absolute time when it is set.
 */
struct ir0_timerfd
{
	ir0_spinlock_t lock;	/* expire_ns, interval_ns and ticks */
	int clockid;
	struct timer_list timer;
	uint64_t expire_ns;	/* monotonic; 0 when disarmed */
	uint64_t interval_ns;
	uint64_t ticks;		/* expirations not yet read */
	int settime_flags;	/* of the last timerfd_settime(), for fdinfo */
	wait_queue_head_t wait;	/* readers and pollers */
};

/*
 * Linux timerfd_tmrproc(): count this expiration and every interval that
 * already passed, re-arm a periodic timer, and wake readers and pollers.
 */
static void timerfd_fire(struct timer_list *timer)
{
	struct ir0_timerfd *t = from_timer(t, timer, timer);
	uint64_t now = ktime_get_ns();
	unsigned long flags = ir0_spin_lock_irqsave(&t->lock);

	if (t->expire_ns && now >= t->expire_ns)
	{
		t->ticks++;
		if (t->interval_ns)
		{
			uint64_t missed = (now - t->expire_ns) / t->interval_ns;

			t->ticks += missed;
			t->expire_ns += (missed + 1) * t->interval_ns;
			mod_timer(&t->timer, t->expire_ns);
		}
		else
			t->expire_ns = 0;
	}
	ir0_spin_unlock_irqrestore(&t->lock, flags);
	wake_up(&t->wait);
}

/* The expirations since the last call, which this one forgets. */
static uint64_t timerfd_take(struct ir0_timerfd *t)
{
	unsigned long flags = ir0_spin_lock_irqsave(&t->lock);
	uint64_t v = t->ticks;

	t->ticks = 0;
	ir0_spin_unlock_irqrestore(&t->lock, flags);
	return v;
}

/* Linux timerfd_read(): waits for the next expiration when there is none. */
static int64_t timerfd_read(struct file *f, void *buf, size_t count)
{
	struct ir0_timerfd *t = f->private_data;
	unsigned long flags;
	int64_t ret;
	uint64_t v;

	if (count < sizeof(v))
		return -EINVAL;
	while ((v = timerfd_take(t)) == 0)
	{
		if (file_nonblock(f))
			return -EAGAIN;
		ret = file_wait_event(f, POLLIN, 0);
		if (ret < 0)
			return ret;
	}
	if (copy_to_user(buf, &v, sizeof(v)) == 0)
		return (int64_t)sizeof(v);
	flags = ir0_spin_lock_irqsave(&t->lock);
	t->ticks += v;
	ir0_spin_unlock_irqrestore(&t->lock, flags);
	return -EFAULT;
}

static unsigned int timerfd_poll(struct file *f, poll_table *pt)
{
	struct ir0_timerfd *t = f->private_data;
	unsigned long flags;
	uint64_t ticks;

	poll_wait(f, &t->wait, pt);
	flags = ir0_spin_lock_irqsave(&t->lock);
	ticks = t->ticks;
	ir0_spin_unlock_irqrestore(&t->lock, flags);
	return ticks > 0 ? POLL_READABLE : 0;
}

static void timerfd_release(struct file *f)
{
	struct ir0_timerfd *t = f->private_data;

	del_timer_sync(&t->timer);
	kfree(t);
}

static int timespec_to_ns(const struct timespec *ts, uint64_t *ns)
{
	if (ts->tv_sec < 0 || ts->tv_nsec < 0 || ts->tv_nsec >= (long)NSEC_PER_SEC)
		return -EINVAL;
	*ns = (uint64_t)ts->tv_sec * NSEC_PER_SEC + (uint64_t)ts->tv_nsec;
	return 0;
}

static void ns_to_timespec(uint64_t ns, struct timespec *ts)
{
	ts->tv_sec = (time_t)(ns / NSEC_PER_SEC);
	ts->tv_nsec = (long)(ns % NSEC_PER_SEC);
}

/* With the lock held: the time left and the interval, as timerfd_gettime() reports them. */
static void timerfd_get(struct ir0_timerfd *t, struct itimerspec *cur)
{
	uint64_t now = ktime_get_ns();

	memset(cur, 0, sizeof(*cur));
	if (t->expire_ns > now)
		ns_to_timespec(t->expire_ns - now, &cur->it_value);
	else if (t->expire_ns)
		cur->it_value.tv_nsec = 1;	/* due, not yet fired */
	ns_to_timespec(t->interval_ns, &cur->it_interval);
}

/* Linux timerfd_show(). */
static int timerfd_show_fdinfo(struct file *f, char *buf, size_t count)
{
	struct ir0_timerfd *t = f->private_data;
	unsigned long flags = ir0_spin_lock_irqsave(&t->lock);
	struct itimerspec cur;
	uint64_t ticks = t->ticks;
	int sflags = t->settime_flags;

	timerfd_get(t, &cur);
	ir0_spin_unlock_irqrestore(&t->lock, flags);
	return snprintf(buf, count,
			"clockid: %d\nticks: %llu\nsettime flags: 0%o\n"
			"it_value: (%llu, %llu)\nit_interval: (%llu, %llu)\n",
			t->clockid, (unsigned long long)ticks, (unsigned int)sflags,
			(unsigned long long)cur.it_value.tv_sec,
			(unsigned long long)cur.it_value.tv_nsec,
			(unsigned long long)cur.it_interval.tv_sec,
			(unsigned long long)cur.it_interval.tv_nsec);
}

static const struct file_operations timerfd_fops = {
	.type = FILE_TIMERFD,
	.name = "[timerfd]",
	.read = timerfd_read,
	.poll = timerfd_poll,
	.llseek = noop_llseek,
	.show_fdinfo = timerfd_show_fdinfo,
	.release = timerfd_release,
};

/* Linux timerfd_create(): CLOCK_MONOTONIC, CLOCK_BOOTTIME or CLOCK_REALTIME. */
int64_t sys_timerfd_create(int clockid, int flags)
{
	struct ir0_timerfd *t;
	int fd;

	if (clockid != CLOCK_MONOTONIC && clockid != CLOCK_REALTIME &&
	    clockid != CLOCK_BOOTTIME)
		return -EINVAL;
	if (flags & ~(IR0_TFD_CLOEXEC | IR0_TFD_NONBLOCK))
		return -EINVAL;
	t = kmalloc(sizeof(*t));
	if (!t)
		return -ENOMEM;
	memset(t, 0, sizeof(*t));
	t->lock = (ir0_spinlock_t)IR0_SPINLOCK_INIT(IR0_LOCK_SUBSYS);
	t->clockid = clockid;
	init_waitqueue_head(&t->wait);
	timer_setup(&t->timer, timerfd_fire);
	fd = anon_file_getfd(&timerfd_fops, t,
			     O_RDWR | (flags & (O_CLOEXEC | O_NONBLOCK)));
	if (fd < 0)
		kfree(t);
	return fd;
}

int64_t sys_timerfd_settime(int fd, int flags, const struct itimerspec *new_value,
			    struct itimerspec *old_value)
{
	struct file *f __free(fput) = fget(fd);
	struct ir0_timerfd *t;
	struct itimerspec nv;
	struct itimerspec ov;
	uint64_t value_ns;
	uint64_t interval_ns;
	uint64_t now;
	unsigned long irq;
	int due;

	if (flags & ~(IR0_TFD_TIMER_ABSTIME | IR0_TFD_TIMER_CANCEL_ON_SET))
		return -EINVAL;
	if (!f)
		return -EBADF;
	if (!file_is(f, FILE_TIMERFD))
		return -EINVAL;
	t = f->private_data;
	if (!new_value || get_itimerspec64(&nv, new_value) != 0)
		return -EFAULT;
	if (timespec_to_ns(&nv.it_value, &value_ns) < 0 ||
	    timespec_to_ns(&nv.it_interval, &interval_ns) < 0)
		return -EINVAL;
	irq = ir0_spin_lock_irqsave(&t->lock);
	timerfd_get(t, &ov);
	now = ktime_get_ns();
	t->ticks = 0;
	t->settime_flags = flags;
	t->interval_ns = interval_ns;
	if (value_ns == 0)
		t->expire_ns = 0;
	else if (flags & IR0_TFD_TIMER_ABSTIME)
	{
		/* An absolute CLOCK_REALTIME time, moved to the monotonic clock. */
		if (t->clockid == CLOCK_REALTIME)
		{
			uint64_t real = ktime_get_real_ns();

			value_ns = value_ns > real ? now + (value_ns - real) : now;
		}
		t->expire_ns = value_ns ? value_ns : 1;
	}
	else
		t->expire_ns = now + value_ns;
	/* Under the lock: the timer is always set for expire_ns. */
	due = t->expire_ns && t->expire_ns <= now;
	if (t->expire_ns && !due)
		mod_timer(&t->timer, t->expire_ns);
	ir0_spin_unlock_irqrestore(&t->lock, irq);
	if (due)
		timerfd_fire(&t->timer);
	if (old_value && put_itimerspec64(&ov, old_value) != 0)
		return -EFAULT;
	return 0;
}

int64_t sys_timerfd_gettime(int fd, struct itimerspec *curr_value)
{
	struct file *f __free(fput) = fget(fd);
	struct ir0_timerfd *t;
	struct itimerspec ov;
	unsigned long irq;

	if (!f)
		return -EBADF;
	if (!file_is(f, FILE_TIMERFD))
		return -EINVAL;
	t = f->private_data;
	irq = ir0_spin_lock_irqsave(&t->lock);
	timerfd_get(t, &ov);
	ir0_spin_unlock_irqrestore(&t->lock, irq);
	if (!curr_value || put_itimerspec64(&ov, curr_value) != 0)
		return -EFAULT;
	return 0;
}
