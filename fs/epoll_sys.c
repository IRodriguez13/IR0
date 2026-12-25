/**
 * IR0 Kernel — Core system software
 * Copyright (C) 2026  Iván Rodriguez
 *
 * This file is part of the IR0 Operating System.
 * Distributed under the terms of the GNU General Public License v3.0.
 * See the LICENSE file in the project root for full license information.
 *
 * File: epoll_sys.c
 * Description: Minimal epoll_create1/ctl/wait + pselect6 (poll-backed).
 */

/* SPDX-License-Identifier: GPL-3.0-only */

#include "epoll_syscalls.h"
#include "io_syscalls.h"
#include "syscalls_glue.h"
#include <ir0/copy_user.h>
#include <ir0/errno.h>
#include <ir0/mutex.h>
#include <ir0/poll.h>
#include <ir0/process.h>
#include <ir0/fcntl.h>
#include <ir0/file.h>
#include <ir0/kmem.h>
#include <ir0/time.h>
#include <ir0/clock.h>
#include <ir0/timekeeping.h>
#include <string.h>

#define EPOLL_CTL_ADD 1
#define EPOLL_CTL_DEL 2
#define EPOLL_CTL_MOD 3
#define EPOLLEXCLUSIVE	(1u << 28)
#define EPOLLWAKEUP	(1u << 29)
#define EPOLLONESHOT	(1u << 30)
#define EPOLLET		(1u << 31)
/* Linux EP_MAX_NESTS: how deep epoll descriptors may watch each other. */
#define EP_MAX_NESTS	4
/* Linux EP_PRIVATE_BITS: flags of the watch, not events. */
#define EP_PRIVATE_BITS	(EPOLLWAKEUP | EPOLLONESHOT | EPOLLET | EPOLLEXCLUSIVE)

struct epoll_event
{
	uint32_t events;
	uint64_t data;
} __attribute__((packed));

struct epoll_interest
{
	int fd;
	uint32_t events;
	uint64_t data;
	/* EPOLLET: the events last reported, and the file's wakes then. */
	uint32_t seen;
	unsigned int seq;
	unsigned int now;	/* in a wait's copy: the file's wakes it saw */
};

/*
 * One instance per epoll_create1() call (Linux struct eventpoll), freed with
 * its open file. The watch list is under mtx and grows on demand: Linux
 * bounds instances by RLIMIT_NOFILE and watches by memory (max_user_watches),
 * so the only failures are EMFILE and ENOMEM.
 */
struct epoll_state
{
	struct mutex mtx;
	int count;
	int cap;
	struct epoll_interest *interest;
};

static void epoll_release(struct file *f)
{
	struct epoll_state *ep = f->private_data;

	kfree(ep->interest);
	kfree(ep);
}

/* Room for one more watch; the list doubles when full. */
static int epoll_interest_reserve(struct epoll_state *ep)
{
	struct epoll_interest *grown;
	int cap;

	if (ep->count < ep->cap)
		return 0;
	cap = ep->cap ? ep->cap * 2 : 8;
	grown = kcalloc((size_t)cap, sizeof(*grown));
	if (!grown)
		return -ENOMEM;
	if (ep->count)
		memcpy(grown, ep->interest, (size_t)ep->count * sizeof(*grown));
	kfree(ep->interest);
	ep->interest = grown;
	ep->cap = cap;
	return 0;
}

/* epoll_ctl(2) on the watch list, ep->mtx held. */
static int epoll_modify(struct epoll_state *ep, int op, int fd,
			const struct epoll_event *ev)
{
	int rc;

	for (int i = 0; i < ep->count; i++)
	{
		if (ep->interest[i].fd != fd)
			continue;
		if (op == EPOLL_CTL_DEL)
		{
			ep->interest[i] = ep->interest[--ep->count];
			return 0;
		}
		if (op == EPOLL_CTL_ADD)
			return -EEXIST;
		/* Linux ep_modify(): a ready watch is reported again, edge or not. */
		if (op == EPOLL_CTL_MOD)
		{
			ep->interest[i].events = ev->events;
			ep->interest[i].data = ev->data;
			ep->interest[i].seen = 0;
			ep->interest[i].seq = poll_wake_seq() - 1U;
			return 0;
		}
		return -EINVAL;
	}

	if (op == EPOLL_CTL_DEL)
		return -ENOENT;
	if (op != EPOLL_CTL_ADD)
		return -EINVAL;
	rc = epoll_interest_reserve(ep);
	if (rc < 0)
		return rc;
	ep->interest[ep->count].fd = fd;
	ep->interest[ep->count].events = ev->events;
	ep->interest[ep->count].data = ev->data;
	ep->interest[ep->count].seen = 0;
	ep->interest[ep->count].seq = poll_wake_seq() - 1U;
	ep->count++;
	return 0;
}

/* Serializes the additions of epoll descriptors (Linux epnested_mutex). */
static DEFINE_MUTEX(epoll_nest_mutex);

/*
 * Linux ep_loop_check(): adding @target to @origin closes no cycle and
 * nests no deeper than EP_MAX_NESTS. epoll_nest_mutex held.
 */
static int epoll_loop_check(struct file *origin, struct file *target, int depth)
{
	struct epoll_state *ep = target->private_data;
	int rc = 0;
	int i;

	if (depth > EP_MAX_NESTS)
		return -ELOOP;
	mutex_lock(&ep->mtx);
	for (i = 0; rc == 0 && i < ep->count; i++)
	{
		struct file *f __free(fput) = fget(ep->interest[i].fd);

		if (f && file_is(f, FILE_EPOLL))
			rc = f == origin ? -ELOOP : epoll_loop_check(origin, f, depth + 1);
	}
	mutex_unlock(&ep->mtx);
	return rc;
}

int64_t sys_epoll_ctl(int epfd, int op, int fd, struct epoll_event *event)
{
	struct file *epf __free(fput) = fget(epfd);
	struct file *f __free(fput) = fget(fd);
	struct epoll_state *ep;
	struct epoll_event ev = { 0 };
	bool nested;
	int rc;

	/* Linux order: the event, both descriptors, then what they are. */
	if (op != EPOLL_CTL_DEL && copy_from_user(&ev, event, sizeof(ev)) != 0)
		return -EFAULT;
	if (!epf || !f)
		return -EBADF;
	if (!file_is(epf, FILE_EPOLL) || f == epf)
		return -EINVAL;
	ep = epf->private_data;
	nested = op == EPOLL_CTL_ADD && file_is(f, FILE_EPOLL);
	if (nested)
	{
		mutex_lock(&epoll_nest_mutex);
		rc = epoll_loop_check(epf, f, 1);
		if (rc != 0)
		{
			mutex_unlock(&epoll_nest_mutex);
			return rc;
		}
	}
	mutex_lock(&ep->mtx);
	rc = epoll_modify(ep, op, fd, &ev);
	mutex_unlock(&ep->mtx);
	if (nested)
		mutex_unlock(&epoll_nest_mutex);
	return rc;
}

/*
 * A copy of the watch list: epoll_ctl() from another task may grow or
 * reorder it while the caller sleeps.
 */
static int epoll_snapshot(struct epoll_state *ep, struct epoll_interest **items,
			  struct pollfd **pfds, unsigned int *nfds)
{
	int ret = 0;
	int i;

	mutex_lock(&ep->mtx);
	if (ep->count > 0)
	{
		*items = kcalloc((size_t)ep->count, sizeof(**items));
		*pfds = kcalloc((size_t)ep->count, sizeof(**pfds));
		if (!*items || !*pfds)
			ret = -ENOMEM;
	}
	for (i = 0; ret == 0 && i < ep->count; i++)
	{
		(*items)[i] = ep->interest[i];
		(*pfds)[i].fd = ep->interest[i].fd;
	}
	*nfds = (unsigned int)ep->count;
	mutex_unlock(&ep->mtx);
	return ret;
}

struct epoll_wait_set
{
	struct epoll_interest *items;
	struct pollfd *pfds;		/* revents: what is reported */
	unsigned int nfds;
};

/*
 * The poll table epoll looks at a file with: it counts the wakes of the
 * queues the file's ->poll() names (Linux tells each one to the watch,
 * ep_poll_callback()) and passes them on to the waiter's own table.
 */
struct epoll_probe
{
	poll_table pt;
	poll_table *outer;
	unsigned int queues;
	unsigned int seq;
};

/*
 * A file without poll() is always ready and has no wake-ups (Linux
 * vfs_poll(): DEFAULT_POLLMASK): no new edge comes from it.
 */
static bool fd_wakes(int fd)
{
	struct file *f __free(fput) = fget(fd);

	return f && f->op->poll;
}

static void epoll_probe_queue(struct file *f, struct wait_queue_head *wq, poll_table *pt)
{
	struct epoll_probe *p = (struct epoll_probe *)pt;

	p->queues++;
	p->seq += wq->seq;
	poll_wait(f, wq, p->outer);
}

/*
 * Linux ep_send_events(): a watch is ready when its file has one of its
 * events (errors and hang-ups always); an EPOLLONESHOT one that fired has
 * none until EPOLL_CTL_MOD. An EPOLLET one is reported again only for an
 * event it has not reported, or after a wake of its file since its last
 * report. A file with no queue of its own counts poll_wake_check(); one
 * without ->poll() never wakes.
 */
static int epoll_ready(void *arg, poll_table *pt)
{
	struct epoll_wait_set *set = arg;
	unsigned int global = poll_wake_seq();
	int count = 0;
	unsigned int i;

	for (i = 0; i < set->nfds; i++)
	{
		struct epoll_interest *it = &set->items[i];
		struct epoll_probe probe = {
			.pt = { ._qproc = epoll_probe_queue }, .outer = pt
		};
		unsigned int mask = 0;

		if (it->events & ~EP_PRIVATE_BITS)
			mask = fd_poll_mask(it->fd, &probe.pt);
		if ((mask & POLL_BUSY_LOOP) || probe.pt.busy)
			pt->busy = 1;
		it->now = probe.queues ? probe.seq : global;
		mask &= ~POLL_BUSY_LOOP;
		if (mask & POLLNVAL)
			mask = 0;
		mask &= (it->events & 0xFFFFu) | POLLERR | POLLHUP;
		if ((it->events & EPOLLET) && !(mask & ~it->seen) &&
		    (it->now == it->seq || !fd_wakes(it->fd)))
			mask = 0;
		set->pfds[i].revents = (short)mask;
		if (mask)
			count++;
	}
	return count;
}

/* Keep what this wait reported for EPOLLET and EPOLLONESHOT watches. */
static void epoll_commit(struct epoll_state *ep, const struct epoll_wait_set *set,
			 unsigned int reported)
{
	unsigned int i;
	int k;

	mutex_lock(&ep->mtx);
	for (i = 0; i < set->nfds; i++)
	{
		const struct epoll_interest *it = &set->items[i];
		uint32_t seen = i < reported ? (uint16_t)set->pfds[i].revents : 0;

		if (!(it->events & (EPOLLET | EPOLLONESHOT)))
			continue;
		for (k = 0; k < ep->count; k++)
		{
			struct epoll_interest *w = &ep->interest[k];

			/* A watch changed meanwhile is reported anew. */
			if (w->fd != it->fd || w->events != it->events || w->data != it->data)
				continue;
			if (seen)
			{
				w->seen = seen;
				w->seq = it->now;
			}
			if (seen && (w->events & EPOLLONESHOT))
				w->events &= EP_PRIVATE_BITS;
			break;
		}
	}
	mutex_unlock(&ep->mtx);
}

/*
 * Linux ep_eventpoll_poll(): readable when epoll_wait(2) would return an
 * event now, never writable. A poller of @f sleeps on the queues of the
 * files @f watches. EPOLL_CTL_ADD keeps the nesting finite.
 */
static unsigned int epoll_poll(struct file *f, poll_table *pt)
{
	struct epoll_interest *items __free(kfree) = NULL;
	struct pollfd *pfds __free(kfree) = NULL;
	struct epoll_wait_set set;
	poll_table probe = { 0 };
	unsigned int nfds = 0;
	int ready;

	if (epoll_snapshot(f->private_data, &items, &pfds, &nfds) != 0)
		return POLLERR;
	set = (struct epoll_wait_set){ .items = items, .pfds = pfds, .nfds = nfds };
	ready = epoll_ready(&set, pt ? pt : &probe);
	return ready > 0 ? POLL_READABLE : 0;
}

/* One line per watch (Linux ep_show_fdinfo(), without the target's pos/ino). */
static int epoll_show_fdinfo(struct file *f, char *buf, size_t count)
{
	struct epoll_state *ep = f->private_data;
	size_t off = 0;
	int i;

	mutex_lock(&ep->mtx);
	for (i = 0; i < ep->count && off + 1 < count; i++)
	{
		int n = snprintf(buf + off, count - off,
				 "tfd: %8d events: %8x data: %16llx\n",
				 ep->interest[i].fd, ep->interest[i].events,
				 (unsigned long long)ep->interest[i].data);

		if (n < 0)
			break;
		off += (size_t)n;
	}
	mutex_unlock(&ep->mtx);
	return (int)off;
}

static const struct file_operations epoll_fops = {
	.type = FILE_EPOLL,
	.name = "[eventpoll]",
	.poll = epoll_poll,
	.show_fdinfo = epoll_show_fdinfo,
	.llseek = noop_llseek,
	.release = epoll_release,
};

int64_t sys_epoll_create1(int flags)
{
	struct epoll_state *ep;
	int fd;

	if (flags & ~O_CLOEXEC)
		return -EINVAL;
	ep = kmalloc(sizeof(*ep));
	if (!ep)
		return -ENOMEM;
	memset(ep, 0, sizeof(*ep));
	mutex_init(&ep->mtx);
	fd = anon_file_getfd(&epoll_fops, ep, O_RDWR | flags);
	if (fd < 0)
		kfree(ep);
	return fd;
}

int64_t sys_epoll_wait(int epfd, struct epoll_event *events, int maxevents,
		       int timeout)
{
	struct file *epf __free(fput) = fget(epfd);
	struct epoll_interest *items __free(kfree) = NULL;
	struct pollfd *pfds __free(kfree) = NULL;
	struct epoll_wait_set set;
	unsigned int nfds = 0;
	unsigned int last = 0;
	poll_table probe = { 0 };
	int ready;
	int out = 0;
	int rc;
	uint64_t expire;

	if (maxevents <= 0)
		return -EINVAL;
	/*
	 * Linux do_epoll_wait(): a buffer outside userspace is EFAULT before
	 * the wait; the events are copied out only once some are ready.
	 */
	if (!events ||
	    !access_ok(events,
		       (size_t)maxevents * sizeof(struct epoll_event)))
		return -EFAULT;

	if (!epf)
		return -EBADF;
	if (!file_is(epf, FILE_EPOLL))
		return -EINVAL;
	rc = epoll_snapshot(epf->private_data, &items, &pfds, &nfds);
	if (rc != 0)
		return rc;
	set = (struct epoll_wait_set){ .items = items, .pfds = pfds, .nfds = nfds };
	expire = (timeout < 0) ? (uint64_t)-1
			       : ktime_get_ns() + (uint64_t)timeout * NSEC_PER_MSEC;

	ready = epoll_ready(&set, &probe);
	if (ready == 0 && timeout != 0)
	{
		/* Linux ep_poll(): a signal ends the wait with EINTR, never a restart. */
		if (signal_pending(process_get_current()))
			return -EINTR;
		ready = poll_wait_until(epoll_ready, &set, expire);
		if (ready < 0)
			return -EINTR;
	}

	for (unsigned int i = 0; i < nfds && out < maxevents; i++)
	{
		struct epoll_event ev;

		last = i + 1;
		if (pfds[i].revents == 0)
			continue;
		/* EPOLL* event bits are the POLL* ones. */
		ev.events = (uint16_t)pfds[i].revents;
		ev.data = items[i].data;
		if (copy_to_user(&events[out], &ev, sizeof(ev)) != 0)
			return -EFAULT;
		out++;
	}
	epoll_commit(epf->private_data, &set, last);
	return out;
}

int64_t sys_epoll_pwait(int epfd, struct epoll_event *events, int maxevents,
			int timeout, const void *sigmask, size_t sigsetsize)
{
	uint64_t saved_mask = 0;
	int applied = 0;
	int64_t ret;
	int rc;

	rc = io_temp_sigmask_begin(sigmask, sigsetsize, &applied, &saved_mask);
	if (rc < 0)
		return rc;
	ret = sys_epoll_wait(epfd, events, maxevents, timeout);
	io_temp_sigmask_end(applied, saved_mask, ret);
	return ret;
}

int64_t sys_pselect6(int nfds, fd_set *readfds, fd_set *writefds,
		     fd_set *exceptfds, const struct timespec *timeout,
		     const void *sigmask)
{
	struct
	{
		const void *ss;
		size_t ss_len;
	} pack;
	struct timespec ts;
	uint64_t saved_mask = 0;
	int timeout_ms = -1;
	int has_timeout = 0;
	int applied = 0;
	uint64_t start_ms = 0;
	int64_t ret;
	int rc;

	/* Linux pselect6 6th arg is { sigset_t *ss; size_t ss_len }. */
	if (sigmask)
	{
		if (copy_from_user(&pack, sigmask, sizeof(pack)) != 0)
			return -EFAULT;
		rc = io_temp_sigmask_begin(pack.ss, pack.ss_len, &applied,
					   &saved_mask);
		if (rc < 0)
			return rc;
	}

	if (timeout)
	{
		if (copy_from_user(&ts, timeout, sizeof(ts)) != 0)
		{
			io_temp_sigmask_end(applied, saved_mask, -EFAULT);
			return -EFAULT;
		}
		if (ts.tv_sec < 0 || ts.tv_nsec < 0 || ts.tv_nsec >= 1000000000L)
		{
			io_temp_sigmask_end(applied, saved_mask, -EINVAL);
			return -EINVAL;
		}
		timeout_ms = (int)(ts.tv_sec * 1000 + ts.tv_nsec / 1000000);
		has_timeout = 1;
		start_ms = clock_get_uptime_milliseconds();
	}

	ret = io_select_timeout_ms(nfds, readfds, writefds, exceptfds,
				   timeout_ms, has_timeout);
	if (has_timeout && timeout)
	{
		uint64_t now = clock_get_uptime_milliseconds();
		uint64_t elapsed = (now > start_ms) ? now - start_ms : 0;
		uint64_t remain = 0;

		if (timeout_ms > 0 && elapsed < (uint64_t)timeout_ms)
			remain = (uint64_t)timeout_ms - elapsed;
		ts.tv_sec = (time_t)(remain / 1000);
		ts.tv_nsec = (long)((remain % 1000) * 1000000L);
		if (copy_to_user((void *)timeout, &ts, sizeof(ts)) != 0 &&
		    ret >= 0)
			ret = -EFAULT;
	}
	io_temp_sigmask_end(applied, saved_mask, ret);
	return ret;
}
