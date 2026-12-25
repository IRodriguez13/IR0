/* SPDX-License-Identifier: GPL-3.0-only */
/**
 * IR0 Kernel — Core system software
 * Copyright (C) 2026  Iván Rodriguez
 *
 * File: drm_vblank.c
 * Description: Vertical blanks, page flips and DRM events (Linux
 * drm_vblank.c, drm_file.c's event queue and drm_plane.c's page flip).
 * A CRTC's vblank count follows from the monotonic clock and the period
 * of its mode, as Linux's vblank timer for devices without a vblank
 * interrupt does; a timer runs only while an event or a waiter needs the
 * next one. Events are read from the card's file.
 */

#include "drm_internal.h"

#include <drm/drm.h>
#include <drm/drm_mode.h>
#include <ir0/copy_user.h>
#include <ir0/errno.h>
#include <ir0/file.h>
#include <ir0/kmem.h>
#include <ir0/mutex.h>
#include <ir0/poll.h>
#include <ir0/spinlock.h>
#include <ir0/timekeeping.h>
#include <string.h>

/* Linux drm_file.event_space. */
#define DRM_EVENT_SPACE 4096
/* Linux drm_wait_vblank_ioctl() gives up after 3 s. */
#define DRM_VBLANK_WAIT_NS 3000000000ull
#define DRM_VBLANK_DEFAULT_PERIOD_NS 16666667ull
#define DRM_VBLANK_REQ_FLAGS (_DRM_VBLANK_TYPES_MASK | _DRM_VBLANK_FLAGS_MASK | \
			      _DRM_VBLANK_HIGH_CRTC_MASK)

struct drm_pending_event
{
	struct drm_pending_event *next;
	struct drm_file *file;
	uint64_t sequence;		/* the vblank that sends it */
	struct drm_event_vblank ev;
};

/* Event queues and vblank state of every device (Linux dev->event_lock). */
static ir0_spinlock_t drm_event_lock = IR0_SPINLOCK_INIT(IR0_LOCK_SUBSYS);

/* The vblank count of @crtc now, and when that vblank was. Under the lock. */
static uint64_t drm_vblank_count_locked(const struct drm_crtc *crtc, uint64_t *when)
{
	const struct drm_vblank_crtc *v = &crtc->vblank;
	uint64_t now = ktime_get_ns();
	uint64_t n = v->period_ns && now > v->epoch_ns ? (now - v->epoch_ns) / v->period_ns : 0;

	if (when)
		*when = v->epoch_ns + n * v->period_ns;
	return v->base + n;
}

/* When the vblank after the current one is due. Under the lock. */
static uint64_t drm_vblank_next_locked(const struct drm_crtc *crtc)
{
	uint64_t when;

	drm_vblank_count_locked(crtc, &when);
	return when + crtc->vblank.period_ns;
}

static void drm_event_stamp(struct drm_pending_event *e, uint64_t sequence, uint64_t when)
{
	e->ev.sequence = (uint32_t)sequence;
	e->ev.tv_sec = (uint32_t)(when / 1000000000ull);
	e->ev.tv_usec = (uint32_t)(when % 1000000000ull / 1000);
}

/* Move @e to its file's queue. Under the lock. */
static void drm_event_send_locked(struct drm_pending_event *e)
{
	struct drm_file *file = e->file;

	e->next = NULL;
	*file->event_tail = e;
	file->event_tail = &e->next;
	wake_up(&file->event_wait);
}

static bool drm_vblank_wanted(const struct drm_crtc *crtc)
{
	return crtc->vblank.events || crtc->vblank.waiters;
}

/* Send the events due by now; true when another vblank is wanted. */
static bool drm_vblank_deliver(struct drm_crtc *crtc, uint64_t *next)
{
	struct drm_pending_event **link;
	unsigned long flags = ir0_spin_lock_irqsave(&drm_event_lock);
	uint64_t when;
	uint64_t count = drm_vblank_count_locked(crtc, &when);
	bool wanted;

	link = &crtc->vblank.events;
	while (*link)
	{
		struct drm_pending_event *e = *link;

		if (e->sequence > count)
		{
			link = &e->next;
			continue;
		}
		*link = e->next;
		drm_event_stamp(e, count, when);
		drm_event_send_locked(e);
	}
	wanted = drm_vblank_wanted(crtc);
	*next = when + crtc->vblank.period_ns;
	ir0_spin_unlock_irqrestore(&drm_event_lock, flags);
	return wanted;
}

static void drm_vblank_timer_fn(struct timer_list *timer)
{
	struct drm_crtc *crtc = from_timer(crtc, timer, vblank.timer);
	uint64_t next;

	if (drm_vblank_deliver(crtc, &next))
		mod_timer(&crtc->vblank.timer, next);
	wake_up(&crtc->vblank.queue);
}

/* Make sure the timer fires at the next vblank. */
static void drm_vblank_arm(struct drm_crtc *crtc)
{
	unsigned long flags = ir0_spin_lock_irqsave(&drm_event_lock);
	uint64_t next = drm_vblank_next_locked(crtc);

	ir0_spin_unlock_irqrestore(&drm_event_lock, flags);
	mod_timer(&crtc->vblank.timer, next);
}

void drm_crtc_vblank_init(struct drm_crtc *crtc)
{
	timer_setup(&crtc->vblank.timer, drm_vblank_timer_fn);
	init_waitqueue_head(&crtc->vblank.queue);
	crtc->vblank.period_ns = DRM_VBLANK_DEFAULT_PERIOD_NS;
	crtc->vblank.epoch_ns = ktime_get_ns();
}

/*
 * @crtc lights with @mode: the count goes on from where it was at the new
 * period (Linux drm_crtc_vblank_on()).
 */
void drm_crtc_vblank_on(struct drm_crtc *crtc, const struct drm_display_mode *mode)
{
	unsigned long flags = ir0_spin_lock_irqsave(&drm_event_lock);
	uint64_t period = DRM_VBLANK_DEFAULT_PERIOD_NS;

	if (mode->clock > 0 && mode->htotal && mode->vtotal)
		period = (uint64_t)mode->htotal * mode->vtotal * 1000000ull / (uint64_t)mode->clock;
	crtc->vblank.base = drm_vblank_count_locked(crtc, NULL);
	crtc->vblank.epoch_ns = ktime_get_ns();
	crtc->vblank.period_ns = period ? period : DRM_VBLANK_DEFAULT_PERIOD_NS;
	crtc->vblank.flip_sequence = 0;
	ir0_spin_unlock_irqrestore(&drm_event_lock, flags);
}

/* @crtc goes dark: its pending events go out now (Linux drm_crtc_vblank_off()). */
void drm_crtc_vblank_off(struct drm_crtc *crtc)
{
	unsigned long flags = ir0_spin_lock_irqsave(&drm_event_lock);
	uint64_t when;
	uint64_t count = drm_vblank_count_locked(crtc, &when);

	while (crtc->vblank.events)
	{
		struct drm_pending_event *e = crtc->vblank.events;

		crtc->vblank.events = e->next;
		drm_event_stamp(e, count, when);
		drm_event_send_locked(e);
	}
	crtc->vblank.flip_sequence = 0;
	ir0_spin_unlock_irqrestore(&drm_event_lock, flags);
	del_timer(&crtc->vblank.timer);
	wake_up(&crtc->vblank.queue);
}

/* A flip on @crtc completes at the next vblank; until then another is busy. */
bool drm_crtc_flip_pending(struct drm_crtc *crtc)
{
	unsigned long flags = ir0_spin_lock_irqsave(&drm_event_lock);
	bool pending = crtc->vblank.flip_sequence &&
		       drm_vblank_count_locked(crtc, NULL) < crtc->vblank.flip_sequence;

	ir0_spin_unlock_irqrestore(&drm_event_lock, flags);
	return pending;
}

/* Reserve room in @file's queue for an event of @type (Linux drm_event_reserve_init()). */
struct drm_pending_event *drm_event_reserve(struct drm_file *file, struct drm_crtc *crtc,
					    uint32_t type, uint64_t user_data)
{
	struct drm_pending_event *e;
	unsigned long flags;

	flags = ir0_spin_lock_irqsave(&drm_event_lock);
	if (file->event_space < sizeof(e->ev))
	{
		ir0_spin_unlock_irqrestore(&drm_event_lock, flags);
		return NULL;
	}
	file->event_space -= sizeof(e->ev);
	ir0_spin_unlock_irqrestore(&drm_event_lock, flags);
	e = kmalloc(sizeof(*e));
	if (!e)
	{
		flags = ir0_spin_lock_irqsave(&drm_event_lock);
		file->event_space += sizeof(e->ev);
		ir0_spin_unlock_irqrestore(&drm_event_lock, flags);
		return NULL;
	}
	e->file = file;
	e->ev.base.type = type;
	e->ev.base.length = sizeof(e->ev);
	e->ev.user_data = user_data;
	e->ev.crtc_id = crtc->base.id;
	return e;
}

void drm_event_cancel(struct drm_pending_event *e)
{
	unsigned long flags = ir0_spin_lock_irqsave(&drm_event_lock);

	e->file->event_space += sizeof(e->ev);
	ir0_spin_unlock_irqrestore(&drm_event_lock, flags);
	kfree(e);
}

/*
 * Send @e at vblank @sequence of @crtc, now if that has passed; @flip
 * marks a page flip that is busy until then.
 */
void drm_event_queue(struct drm_crtc *crtc, struct drm_pending_event *e, uint64_t sequence)
{
	unsigned long flags = ir0_spin_lock_irqsave(&drm_event_lock);
	uint64_t when;
	uint64_t count = drm_vblank_count_locked(crtc, &when);

	if (sequence <= count || !crtc->state.active)
	{
		drm_event_stamp(e, count, when);
		drm_event_send_locked(e);
		ir0_spin_unlock_irqrestore(&drm_event_lock, flags);
		return;
	}
	e->sequence = sequence;
	e->next = crtc->vblank.events;
	crtc->vblank.events = e;
	ir0_spin_unlock_irqrestore(&drm_event_lock, flags);
	drm_vblank_arm(crtc);
}

/* The page flip just committed on @crtc completes at the next vblank. */
uint64_t drm_crtc_arm_flip(struct drm_crtc *crtc)
{
	unsigned long flags = ir0_spin_lock_irqsave(&drm_event_lock);
	uint64_t next = drm_vblank_count_locked(crtc, NULL) + 1;

	crtc->vblank.flip_sequence = next;
	ir0_spin_unlock_irqrestore(&drm_event_lock, flags);
	return next;
}

struct drm_vblank_wait
{
	struct drm_crtc *crtc;
	uint64_t target;
};

static int drm_vblank_ready(void *arg, poll_table *pt)
{
	struct drm_vblank_wait *w = arg;
	unsigned long flags;
	bool done;

	poll_wait(NULL, &w->crtc->vblank.queue, pt);
	flags = ir0_spin_lock_irqsave(&drm_event_lock);
	done = !w->crtc->state.active ||
	       drm_vblank_count_locked(w->crtc, NULL) >= w->target;
	ir0_spin_unlock_irqrestore(&drm_event_lock, flags);
	return done;
}

/* Sleep until vblank @target of @crtc: 0, -EINTR or -EBUSY after 3 s (Linux). */
int drm_crtc_wait_vblank(struct drm_crtc *crtc, uint64_t target)
{
	struct drm_vblank_wait w = { crtc, target };
	unsigned long flags;
	int ret;

	flags = ir0_spin_lock_irqsave(&drm_event_lock);
	crtc->vblank.waiters++;
	ir0_spin_unlock_irqrestore(&drm_event_lock, flags);
	drm_vblank_arm(crtc);
	ret = poll_wait_until(drm_vblank_ready, &w, ktime_get_ns() + DRM_VBLANK_WAIT_NS);
	flags = ir0_spin_lock_irqsave(&drm_event_lock);
	crtc->vblank.waiters--;
	ir0_spin_unlock_irqrestore(&drm_event_lock, flags);
	if (ret < 0)
		return -EINTR;
	return ret ? 0 : -EBUSY;
}

/* Linux widen_32_to_64(): the 64-bit count nearest @near ending in @narrow. */
static uint64_t drm_widen(uint32_t narrow, uint64_t near)
{
	return near + (int32_t)(narrow - (uint32_t)near);
}

int drm_wait_vblank_ioctl(struct drm_file *file, void *data)
{
	union drm_wait_vblank *req = data;
	struct drm_mode_config *config = &file->dev->mode_config;
	uint32_t type = req->request.type;
	unsigned int pipe;
	struct drm_crtc *crtc;
	unsigned long flags;
	uint64_t when;
	uint64_t count;
	uint64_t target;
	int ret;

	if (!drm_core_check_feature(file->dev, DRIVER_MODESET))
		return -EOPNOTSUPP;
	if ((type & ~DRM_VBLANK_REQ_FLAGS) || (type & _DRM_VBLANK_SIGNAL))
		return -EINVAL;
	if (type & _DRM_VBLANK_HIGH_CRTC_MASK)
		pipe = (type & _DRM_VBLANK_HIGH_CRTC_MASK) >> _DRM_VBLANK_HIGH_CRTC_SHIFT;
	else
		pipe = type & _DRM_VBLANK_SECONDARY ? 1 : 0;
	if (pipe >= config->num_crtc)
		return -EINVAL;
	crtc = config->crtcs[pipe];
	if (!crtc->state.active)
		return -EINVAL;
	flags = ir0_spin_lock_irqsave(&drm_event_lock);
	count = drm_vblank_count_locked(crtc, &when);
	ir0_spin_unlock_irqrestore(&drm_event_lock, flags);
	/* A query: the current count and its time. */
	if ((type & _DRM_VBLANK_TYPES_MASK) == _DRM_VBLANK_RELATIVE && !req->request.sequence &&
	    !(type & _DRM_VBLANK_EVENT))
		goto reply;
	if ((type & _DRM_VBLANK_TYPES_MASK) == _DRM_VBLANK_RELATIVE)
		target = count + req->request.sequence;
	else
		target = drm_widen(req->request.sequence, count);
	if ((type & _DRM_VBLANK_NEXTONMISS) && target <= count)
		target = count + 1;
	if (type & _DRM_VBLANK_EVENT)
	{
		struct drm_pending_event *e = drm_event_reserve(file, crtc, DRM_EVENT_VBLANK,
							       req->request.signal);

		if (!e)
			return -ENOMEM;
		drm_event_queue(crtc, e, target);
		req->reply.sequence = (uint32_t)(target > count ? target : count);
		req->reply.tval_sec = 0;
		req->reply.tval_usec = 0;
		return 0;
	}
	ret = drm_crtc_wait_vblank(crtc, target);
	if (ret)
		return ret;
	flags = ir0_spin_lock_irqsave(&drm_event_lock);
	count = drm_vblank_count_locked(crtc, &when);
	ir0_spin_unlock_irqrestore(&drm_event_lock, flags);
reply:
	req->reply.type = type;
	req->reply.sequence = (uint32_t)count;
	req->reply.tval_sec = (long)(when / 1000000000ull);
	req->reply.tval_usec = (long)(when % 1000000000ull / 1000);
	return 0;
}

/* Linux drm_mode_page_flip_ioctl() over an atomic commit of the primary plane. */
int drm_mode_page_flip_ioctl(struct drm_file *file, void *data)
{
	struct drm_mode_crtc_page_flip *req = data;
	struct drm_device *dev = file->dev;
	struct drm_pending_event *e = NULL;
	struct drm_atomic_state *state;
	struct drm_framebuffer *fb;
	struct drm_crtc *crtc;
	int ret;

	if (!drm_core_check_feature(dev, DRIVER_MODESET))
		return -EOPNOTSUPP;
	/* No async flips and no flip targets (GET_CAP says 0). */
	if ((req->flags & ~DRM_MODE_PAGE_FLIP_EVENT) || req->reserved)
		return -EINVAL;
	state = kmalloc(sizeof(*state));
	if (!state)
		return -ENOMEM;
	drm_atomic_state_init(state, dev);
	mutex_lock(&drm_modeset_lock);
	crtc = (struct drm_crtc *)drm_mode_object_find(dev, req->crtc_id, DRM_MODE_OBJECT_CRTC);
	fb = (struct drm_framebuffer *)drm_mode_object_find(dev, req->fb_id, DRM_MODE_OBJECT_FB);
	if (!crtc || !fb)
		ret = -ENOENT;
	else if (!crtc->state.active || !crtc->primary->state.fb)
		ret = -EINVAL;
	else if (drm_crtc_flip_pending(crtc))
		ret = -EBUSY;
	else
	{
		drm_atomic_plane(state, crtc->primary)->fb = fb;
		ret = drm_atomic_check(state, false);
	}
	if (!ret && (req->flags & DRM_MODE_PAGE_FLIP_EVENT))
	{
		e = drm_event_reserve(file, crtc, DRM_EVENT_FLIP_COMPLETE, req->user_data);
		if (!e)
			ret = -ENOMEM;
	}
	if (!ret)
	{
		uint64_t sequence;

		drm_atomic_commit(state);
		sequence = drm_crtc_arm_flip(crtc);
		if (e)
			drm_event_queue(crtc, e, sequence);
	}
	mutex_unlock(&drm_modeset_lock);
	kfree(state);
	return ret;
}

/* read(2) on the card: whole events, oldest first (Linux drm_read()). */
int64_t drm_read(struct file *f, void *buf, size_t count)
{
	struct drm_file *file = f->private_data;
	size_t done = 0;
	int64_t ret;

	for (;;)
	{
		for (;;)
		{
			unsigned long flags = ir0_spin_lock_irqsave(&drm_event_lock);
			struct drm_pending_event *e = file->event_head;

			if (!e)
			{
				ir0_spin_unlock_irqrestore(&drm_event_lock, flags);
				break;
			}
			/* One that does not fit ends the read, even at 0 bytes. */
			if (e->ev.base.length > count - done)
			{
				ir0_spin_unlock_irqrestore(&drm_event_lock, flags);
				return (int64_t)done;
			}
			file->event_head = e->next;
			if (!file->event_head)
				file->event_tail = &file->event_head;
			ir0_spin_unlock_irqrestore(&drm_event_lock, flags);
			if (copy_to_user((char *)buf + done, &e->ev, e->ev.base.length))
			{
				/* Put it back, as Linux does. */
				flags = ir0_spin_lock_irqsave(&drm_event_lock);
				e->next = file->event_head;
				if (!file->event_head)
					file->event_tail = &e->next;
				file->event_head = e;
				ir0_spin_unlock_irqrestore(&drm_event_lock, flags);
				return done ? (int64_t)done : -EFAULT;
			}
			done += e->ev.base.length;
			drm_event_cancel(e);
		}
		if (done || !count)
			return (int64_t)done;
		if (file_nonblock(f))
			return -EAGAIN;
		ret = file_wait_event(f, POLLIN, 0);
		if (ret < 0)
			return ret;
	}
}

unsigned int drm_poll(struct file *f, poll_table *pt)
{
	struct drm_file *file = f->private_data;
	unsigned long flags;
	unsigned int mask;

	poll_wait(f, &file->event_wait, pt);
	flags = ir0_spin_lock_irqsave(&drm_event_lock);
	mask = file->event_head ? POLLIN | POLLRDNORM : 0;
	ir0_spin_unlock_irqrestore(&drm_event_lock, flags);
	return mask;
}

void drm_file_events_init(struct drm_file *file)
{
	file->event_tail = &file->event_head;
	file->event_space = DRM_EVENT_SPACE;
	init_waitqueue_head(&file->event_wait);
}

/* Drop @file's events, sent or still waiting for a vblank. */
void drm_events_release(struct drm_file *file)
{
	struct drm_mode_config *config = &file->dev->mode_config;
	struct drm_pending_event *gone = NULL;
	unsigned long flags = ir0_spin_lock_irqsave(&drm_event_lock);
	unsigned int i;

	for (i = 0; i < config->num_crtc; i++)
	{
		struct drm_pending_event **link = &config->crtcs[i]->vblank.events;

		while (*link)
		{
			struct drm_pending_event *e = *link;

			if (e->file != file)
			{
				link = &e->next;
				continue;
			}
			*link = e->next;
			e->next = gone;
			gone = e;
		}
	}
	while (file->event_head)
	{
		struct drm_pending_event *e = file->event_head;

		file->event_head = e->next;
		e->next = gone;
		gone = e;
	}
	file->event_tail = &file->event_head;
	ir0_spin_unlock_irqrestore(&drm_event_lock, flags);
	while (gone)
	{
		struct drm_pending_event *e = gone;

		gone = e->next;
		kfree(e);
	}
}
