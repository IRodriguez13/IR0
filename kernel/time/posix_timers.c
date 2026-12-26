/**
 * IR0 Kernel — Core system software
 * Copyright (C) 2026  Iván Rodriguez
 *
 * This file is part of the IR0 Operating System.
 * Distributed under the terms of the GNU General Public License v3.0.
 * See the LICENSE file in the project root for full license information.
 *
 * File: posix_timers.c
 * Description: POSIX timers (Linux kernel/time/posix-timers.c): timer_create,
 *              timer_settime, timer_gettime, timer_getoverrun, timer_delete.
 */

/* SPDX-License-Identifier: GPL-3.0-only */

#include <ir0/posix_timers.h>
#include <ir0/copy_user.h>
#include <ir0/errno.h>
#include <ir0/kmem.h>
#include <ir0/process.h>
#include <ir0/pid_namespace.h>
#include <ir0/signals.h>
#include <ir0/spinlock.h>
#include <ir0/time.h>
#include <ir0/timekeeping.h>
#include <ir0/timer.h>
#include <kernel/time/time_syscalls.h>
#include <string.h>

#define SIGEV_SIGNAL 0
#define SIGEV_NONE 1
#define SIGEV_THREAD_ID 4

/* Linux struct sigevent: 64 bytes, the notification first. */
struct k_sigevent
{
	uint64_t value;
	int32_t signo;
	int32_t notify;
	int32_t tid;
	char pad[64 - 20];
};

/*
 * One timer of a process (Linux struct k_itimer). Its expiry is on the
 * monotonic clock; an absolute CLOCK_REALTIME time is moved there when it
 * is set. While its signal waits to be taken, further expiries only count
 * as overruns, which the signal reports when a thread takes it.
 */
struct k_itimer
{
	struct k_itimer *next;
	struct signal_struct *owner;
	struct timer_list timer;
	int id;
	int clockid;
	int notify;
	int signo;
	pid_t target;		/* tgid, or a tid for SIGEV_THREAD_ID */
	uint64_t value;		/* sigev_value */
	uint64_t interval;	/* ns; 0 for a one-shot */
	int queued;		/* its signal waits to be taken */
	int overrun;		/* expiries since it was queued */
	int overrun_last;	/* those of the last signal taken */
};

/* Every process's timer list and every timer's state: a leaf. */
static ir0_spinlock_t posix_timers_lock = IR0_SPINLOCK_INIT(IR0_LOCK_SUBSYS_INNER);

/* The timer @id of @sig, with the lock held; NULL when there is none. */
static struct k_itimer *posix_timer_find(struct signal_struct *sig, int id)
{
	struct k_itimer *it;

	for (it = sig->posix_timers; it; it = it->next)
	{
		if (it->id == id)
			return it;
	}
	return NULL;
}

/* Queue the signal of @it, whose fields the caller copied out of the lock. */
static int posix_timer_send(int signo, int notify, pid_t target, int id,
			    uint64_t value, int overrun)
{
	siginfo_t info;
	process_t *t;
	uint64_t flags;
	int ret = -ESRCH;

	memset(&info, 0, sizeof(info));
	info.si_signo = signo;
	info.si_code = SI_TIMER;
	info._sifields._timer.si_tid = id;
	info._sifields._timer.si_overrun = overrun;
	info._sifields._timer.si_value = value;
	flags = process_registry_lock();
	t = find_task_by_pid(target);
	if (t)
		ret = send_signal_locked(signo, &info, t,
					 notify == SIGEV_THREAD_ID ? 0 : 1);
	process_registry_unlock(flags);
	return ret;
}

/*
 * The timer expired (Linux posix_timer_fn()): signal the process, or count
 * an overrun while its last signal waits; a periodic timer is set again one
 * interval after this expiry, skipping, as overruns, intervals already past.
 */
static void posix_timer_fire(struct timer_list *timer)
{
	struct k_itimer *it = from_timer(it, timer, timer);
	unsigned long flags = ir0_spin_lock_irqsave(&posix_timers_lock);
	int missed = 0;
	int signo = it->signo;
	int notify = it->notify;
	pid_t target = it->target;
	int id = it->id;
	uint64_t value = it->value;

	if (it->interval)
	{
		uint64_t now = ktime_get_ns();
		uint64_t next = timer->expires + it->interval;

		if (next <= now)
		{
			uint64_t skip = (now - next) / it->interval + 1;

			next += skip * it->interval;
			missed = skip > 0x7fffffff ? 0x7fffffff : (int)skip;
		}
		mod_timer(timer, next);
	}
	if (notify == SIGEV_NONE)
	{
		ir0_spin_unlock_irqrestore(&posix_timers_lock, flags);
		return;
	}
	if (it->queued)
	{
		it->overrun += 1 + missed;
		ir0_spin_unlock_irqrestore(&posix_timers_lock, flags);
		return;
	}
	it->queued = 1;
	it->overrun = missed;
	ir0_spin_unlock_irqrestore(&posix_timers_lock, flags);
	if (posix_timer_send(signo, notify, target, id, value, 0) < 0)
	{
		flags = ir0_spin_lock_irqsave(&posix_timers_lock);
		it->queued = 0;
		ir0_spin_unlock_irqrestore(&posix_timers_lock, flags);
	}
}

void posix_timer_signal_taken(process_t *p, siginfo_t *info)
{
	struct k_itimer *it;
	unsigned long flags;

	if (!p || !p->signal || info->si_code != SI_TIMER)
		return;
	flags = ir0_spin_lock_irqsave(&posix_timers_lock);
	it = posix_timer_find(p->signal, info->_sifields._timer.si_tid);
	if (it && it->queued)
	{
		it->overrun_last = it->overrun;
		it->overrun = 0;
		it->queued = 0;
		info->_sifields._timer.si_overrun = it->overrun_last;
	}
	ir0_spin_unlock_irqrestore(&posix_timers_lock, flags);
}

/* The clocks a timer runs on; the CPU-time clocks are not here yet. */
static int posix_timer_clock_ok(int clockid)
{
	return clockid == CLOCK_REALTIME || clockid == CLOCK_MONOTONIC ||
	       clockid == CLOCK_BOOTTIME;
}

/* Check @ev the way Linux good_sigevent() does. */
static int posix_timer_check_event(process_t *self, const struct k_sigevent *ev)
{
	process_t *t;
	uint64_t flags;
	int ok;

	if (ev->notify != SIGEV_SIGNAL && ev->notify != SIGEV_NONE &&
	    ev->notify != SIGEV_THREAD_ID)
		return -EINVAL;
	if (ev->notify != SIGEV_NONE && (ev->signo <= 0 || ev->signo > _NSIG))
		return -EINVAL;
	if (ev->notify != SIGEV_THREAD_ID)
		return 0;
	flags = process_registry_lock();
	t = find_task_by_vpid(ev->tid);
	ok = t && t->tgid == self->tgid;
	process_registry_unlock(flags);
	return ok ? 0 : -EINVAL;
}

int64_t sys_timer_create(int clockid, const void *sevp, int *timer_id)
{
	process_t *self = process_get_current();
	struct signal_struct *sig;
	struct k_sigevent ev;
	struct k_itimer *it;
	unsigned long flags;
	int ret;

	if (!self || !self->signal)
		return -ESRCH;
	if (!posix_timer_clock_ok(clockid))
		return -EINVAL;
	sig = self->signal;
	memset(&ev, 0, sizeof(ev));
	if (sevp)
	{
		if (copy_from_user(&ev, sevp, sizeof(ev)) != 0)
			return -EFAULT;
		ret = posix_timer_check_event(self, &ev);
		if (ret)
			return ret;
	}
	else
		ev.signo = SIGALRM;	/* and sigev_value is the timer id */
	it = kmalloc(sizeof(*it));
	if (!it)
		return -EAGAIN;
	memset(it, 0, sizeof(*it));
	timer_setup(&it->timer, posix_timer_fire);
	it->owner = sig;
	it->clockid = clockid;
	it->notify = ev.notify;
	it->signo = ev.signo;
	it->target = ev.notify == SIGEV_THREAD_ID ? pid_from_vnr(ev.tid)
						  : self->tgid;

	flags = ir0_spin_lock_irqsave(&posix_timers_lock);
	it->id = sig->posix_timer_next_id++;
	it->value = sevp ? ev.value : (uint64_t)it->id;
	it->next = sig->posix_timers;
	sig->posix_timers = it;
	ir0_spin_unlock_irqrestore(&posix_timers_lock, flags);

	if (copy_to_user(timer_id, &it->id, sizeof(it->id)) != 0)
	{
		(void)sys_timer_delete(it->id);
		return -EFAULT;
	}
	return 0;
}

static void ns_to_timespec(uint64_t ns, struct timespec *ts)
{
	ts->tv_sec = (time_t)(ns / NSEC_PER_SEC);
	ts->tv_nsec = (long)(ns % NSEC_PER_SEC);
}

static int timespec_to_ns(const struct timespec *ts, uint64_t *ns)
{
	if (ts->tv_sec < 0 || ts->tv_nsec < 0 || ts->tv_nsec >= (long)NSEC_PER_SEC)
		return -EINVAL;
	*ns = (uint64_t)ts->tv_sec * NSEC_PER_SEC + (uint64_t)ts->tv_nsec;
	return 0;
}

/* With the lock held: what @it has left and reloads with. */
static void posix_timer_get(const struct k_itimer *it, struct itimerspec *cur)
{
	uint64_t now = ktime_get_ns();

	memset(cur, 0, sizeof(*cur));
	if (timer_pending(&it->timer))
	{
		if (it->timer.expires > now)
			ns_to_timespec(it->timer.expires - now, &cur->it_value);
		else
			cur->it_value.tv_nsec = 1;	/* due, not yet fired */
	}
	ns_to_timespec(it->interval, &cur->it_interval);
}

int64_t sys_timer_gettime(int timer_id, struct itimerspec *curr_value)
{
	process_t *self = process_get_current();
	struct itimerspec cur;
	struct k_itimer *it;
	unsigned long flags;

	if (!self || !self->signal)
		return -ESRCH;
	flags = ir0_spin_lock_irqsave(&posix_timers_lock);
	it = posix_timer_find(self->signal, timer_id);
	if (it)
		posix_timer_get(it, &cur);
	ir0_spin_unlock_irqrestore(&posix_timers_lock, flags);
	if (!it)
		return -EINVAL;
	if (copy_to_user(curr_value, &cur, sizeof(cur)) != 0)
		return -EFAULT;
	return 0;
}

int64_t sys_timer_settime(int timer_id, int flags,
			  const struct itimerspec *new_value,
			  struct itimerspec *old_value)
{
	process_t *self = process_get_current();
	struct itimerspec nv;
	struct itimerspec ov;
	struct k_itimer *it;
	uint64_t value;
	uint64_t interval;
	uint64_t now;
	unsigned long irq;

	if (!self || !self->signal)
		return -ESRCH;
	if (copy_from_user(&nv, new_value, sizeof(nv)) != 0)
		return -EFAULT;
	if (flags & ~TIMER_ABSTIME)
		return -EINVAL;
	if (timespec_to_ns(&nv.it_value, &value) < 0 ||
	    timespec_to_ns(&nv.it_interval, &interval) < 0)
		return -EINVAL;

	irq = ir0_spin_lock_irqsave(&posix_timers_lock);
	it = posix_timer_find(self->signal, timer_id);
	if (!it)
	{
		ir0_spin_unlock_irqrestore(&posix_timers_lock, irq);
		return -EINVAL;
	}
	posix_timer_get(it, &ov);
	(void)del_timer(&it->timer);
	/* Setting the timer again starts its overrun count over. */
	it->overrun = 0;
	it->overrun_last = 0;
	it->interval = value ? interval : 0;
	if (value)
	{
		now = ktime_get_ns();
		if (!(flags & TIMER_ABSTIME))
			value = now + value;
		else if (it->clockid == CLOCK_REALTIME)
		{
			uint64_t real = ktime_get_real_ns();

			value = value > real ? now + (value - real) : now;
		}
		mod_timer(&it->timer, value);
	}
	ir0_spin_unlock_irqrestore(&posix_timers_lock, irq);
	if (old_value && copy_to_user(old_value, &ov, sizeof(ov)) != 0)
		return -EFAULT;
	return 0;
}

int64_t sys_timer_getoverrun(int timer_id)
{
	process_t *self = process_get_current();
	struct k_itimer *it;
	unsigned long flags;
	int overrun = 0;

	if (!self || !self->signal)
		return -ESRCH;
	flags = ir0_spin_lock_irqsave(&posix_timers_lock);
	it = posix_timer_find(self->signal, timer_id);
	if (it)
		overrun = it->overrun_last;
	ir0_spin_unlock_irqrestore(&posix_timers_lock, flags);
	return it ? overrun : -EINVAL;
}

/* Unlink @id from @sig; the caller deletes it. */
static struct k_itimer *posix_timer_unlink(struct signal_struct *sig, int id)
{
	struct k_itimer **pp;
	struct k_itimer *it = NULL;
	unsigned long flags = ir0_spin_lock_irqsave(&posix_timers_lock);

	for (pp = &sig->posix_timers; *pp; pp = &(*pp)->next)
	{
		if ((*pp)->id == id)
		{
			it = *pp;
			*pp = it->next;
			break;
		}
	}
	ir0_spin_unlock_irqrestore(&posix_timers_lock, flags);
	return it;
}

int64_t sys_timer_delete(int timer_id)
{
	process_t *self = process_get_current();
	struct k_itimer *it;

	if (!self || !self->signal)
		return -ESRCH;
	it = posix_timer_unlink(self->signal, timer_id);
	if (!it)
		return -EINVAL;
	(void)del_timer_sync(&it->timer);
	kfree(it);
	return 0;
}

void posix_timers_exit(struct signal_struct *sig)
{
	struct k_itimer *it;
	unsigned long flags;

	if (!sig)
		return;
	for (;;)
	{
		flags = ir0_spin_lock_irqsave(&posix_timers_lock);
		it = sig->posix_timers;
		if (it)
			sig->posix_timers = it->next;
		ir0_spin_unlock_irqrestore(&posix_timers_lock, flags);
		if (!it)
			return;
		(void)del_timer_sync(&it->timer);
		kfree(it);
	}
}
