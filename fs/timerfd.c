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
#include <ir0/refcount.h>
#include <ir0/spinlock.h>
#include <ir0/process.h>
#include <ir0/copy_user.h>
#include <ir0/fcntl.h>
#include <ir0/clock.h>
#include <ir0/time.h>
#include <ir0/cpu.h>
#include <string.h>
#include <ir0/files_struct.h>
#include <ir0/poll.h>
#include <ir0/timer.h>
#include <ir0/timekeeping.h>

#define TFD_MAGIC 0x54464421u /* TFD! */

/*
 * One timer per timerfd_create() call, freed with its last reference
 * (Linux struct timerfd_ctx): bounded by RLIMIT_NOFILE and memory. The
 * expiry is kept on the monotonic clock; a CLOCK_REALTIME timer converts
 * its absolute time when it is set.
 */
struct ir0_timerfd
{
	uint32_t magic;
	refcount_t refs;
	ir0_spinlock_t lock;	/* expire_ns, interval_ns and ticks */
	int clockid;
	struct timer_list timer;
	uint64_t expire_ns;	/* monotonic; 0 when disarmed */
	uint64_t interval_ns;
	uint64_t ticks;		/* expirations not yet read */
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
	poll_wake_check();
}

static int ir0_timerfd_is(const struct ir0_timerfd *t)
{
	return t && t->magic == TFD_MAGIC;
}

void ir0_timerfd_acquire(struct ir0_timerfd *t)
{
	if (t && ir0_timerfd_is(t))
		refcount_inc(&t->refs);
}

void ir0_timerfd_release(struct ir0_timerfd *t)
{
	if (!t || !ir0_timerfd_is(t) || !refcount_dec_and_test(&t->refs))
		return;
	del_timer_sync(&t->timer);
	t->magic = 0;
	kfree(t);
}

int ir0_timerfd_poll_readable(struct ir0_timerfd *t)
{
	if (!t || !ir0_timerfd_is(t))
		return 0;
	return t->ticks > 0 ? 1 : 0;
}

/* Linux timerfd_read(): the expirations since the last read, or EAGAIN. */
int64_t ir0_timerfd_read(struct ir0_timerfd *t, void *buf, size_t count)
{
	unsigned long flags;
	uint64_t v;

	if (!t || !ir0_timerfd_is(t) || !buf)
		return -EINVAL;
	if (count < sizeof(uint64_t))
		return -EINVAL;
	flags = ir0_spin_lock_irqsave(&t->lock);
	v = t->ticks;
	t->ticks = 0;
	ir0_spin_unlock_irqrestore(&t->lock, flags);
	if (v == 0)
		return -EAGAIN;
	if (copy_to_user(buf, &v, sizeof(v)) != 0)
	{
		flags = ir0_spin_lock_irqsave(&t->lock);
		t->ticks += v;
		ir0_spin_unlock_irqrestore(&t->lock, flags);
		return -EFAULT;
	}
	return (ssize_t)sizeof(v);
}

/* Linux timerfd_create(): CLOCK_MONOTONIC, CLOCK_BOOTTIME or CLOCK_REALTIME. */
int64_t sys_timerfd_create(int clockid, int flags)
{
	struct ir0_timerfd *t;
	fd_entry_t *tab;
	int fd;

	if (!process_get_current())
		return -ESRCH;
	if (clockid != CLOCK_MONOTONIC && clockid != CLOCK_REALTIME &&
	    clockid != CLOCK_BOOTTIME)
		return -EINVAL;
	if (flags & ~(IR0_TFD_CLOEXEC | IR0_TFD_NONBLOCK))
		return -EINVAL;
	t = kmalloc(sizeof(*t));
	if (!t)
		return -ENOMEM;
	memset(t, 0, sizeof(*t));
	t->magic = TFD_MAGIC;
	refcount_set(&t->refs, 1);
	t->lock = (ir0_spinlock_t)IR0_SPINLOCK_INIT(IR0_LOCK_SUBSYS);
	t->clockid = clockid;
	timer_setup(&t->timer, timerfd_fire);
	fd = fd_alloc_lowest(3);
	tab = fd >= 0 ? get_process_fd_table() : NULL;
	if (!tab)
	{
		ir0_timerfd_release(t);
		return fd < 0 ? fd : -ESRCH;
	}
	memset(&tab[fd], 0, sizeof(tab[fd]));
	tab[fd].in_use = true;
	tab[fd].is_timerfd = true;
	tab[fd].vfs_file = t;
	tab[fd].flags = O_RDWR;
	if (flags & IR0_TFD_NONBLOCK)
		tab[fd].flags |= O_NONBLOCK;
	if (flags & IR0_TFD_CLOEXEC)
		tab[fd].fd_flags = FD_CLOEXEC;
	fd_slot_note_created(&tab[fd]);
	return fd;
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

static struct ir0_timerfd *timerfd_from_fd(int fd)
{
	fd_entry_t *tab;
	struct ir0_timerfd *t;

	if (fd < 0 || fd >= ir0_fd_span())
		return NULL;
	tab = get_process_fd_table();
	if (!tab || !tab[fd].in_use || !tab[fd].is_timerfd || !tab[fd].vfs_file)
		return NULL;
	t = (struct ir0_timerfd *)tab[fd].vfs_file;
	return ir0_timerfd_is(t) ? t : NULL;
}

/* The time left and the interval, as timerfd_gettime() reports them. */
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

int64_t sys_timerfd_settime(int fd, int flags, const struct itimerspec *new_value,
			    struct itimerspec *old_value)
{
	struct ir0_timerfd *t;
	struct itimerspec nv;
	struct itimerspec ov;
	uint64_t value_ns;
	uint64_t interval_ns;
	uint64_t now;
	unsigned long irq;

	if (!process_get_current())
		return -ESRCH;
	if (flags & ~(IR0_TFD_TIMER_ABSTIME | IR0_TFD_TIMER_CANCEL_ON_SET))
		return -EINVAL;
	t = timerfd_from_fd(fd);
	if (!t)
		return -EBADF;
	if (!new_value || copy_from_user(&nv, new_value, sizeof(nv)) != 0)
		return -EFAULT;
	if (timespec_to_ns(&nv.it_value, &value_ns) < 0 ||
	    timespec_to_ns(&nv.it_interval, &interval_ns) < 0)
		return -EINVAL;
	del_timer(&t->timer);
	irq = ir0_spin_lock_irqsave(&t->lock);
	timerfd_get(t, &ov);
	now = ktime_get_ns();
	t->ticks = 0;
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
	ir0_spin_unlock_irqrestore(&t->lock, irq);
	if (t->expire_ns)
	{
		if (t->expire_ns <= now)
			timerfd_fire(&t->timer);
		else
			mod_timer(&t->timer, t->expire_ns);
	}
	if (old_value && copy_to_user(old_value, &ov, sizeof(ov)) != 0)
		return -EFAULT;
	return 0;
}

int64_t sys_timerfd_gettime(int fd, struct itimerspec *curr_value)
{
	struct ir0_timerfd *t;
	struct itimerspec ov;

	if (!process_get_current())
		return -ESRCH;
	t = timerfd_from_fd(fd);
	if (!t)
		return -EBADF;
	timerfd_get(t, &ov);
	if (!curr_value || copy_to_user(curr_value, &ov, sizeof(ov)) != 0)
		return -EFAULT;
	return 0;
}
