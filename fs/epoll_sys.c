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
#include <ir0/refcount.h>
#include <ir0/files_struct.h>
#include <ir0/kmem.h>
#include <ir0/time.h>
#include <ir0/clock.h>
#include <string.h>

#define EPOLL_CTL_ADD 1
#define EPOLL_CTL_DEL 2
#define EPOLL_CTL_MOD 3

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
};

/*
 * One instance per epoll_create1() call (Linux struct eventpoll). Each fd
 * that names it and each system call at work on it hold a reference. The
 * watch list is under mtx and grows on demand: Linux bounds instances by
 * RLIMIT_NOFILE and watches by memory (max_user_watches), so the only
 * failures are EMFILE and ENOMEM.
 */
struct epoll_state
{
	refcount_t refs;
	struct mutex mtx;
	int count;
	int cap;
	struct epoll_interest *interest;
};

/*
 * Linux ep_item_poll(): the watched events that hold, plus EPOLLERR and
 * EPOLLHUP, which are always reported. A closed fd has none.
 */
static int epoll_check_ready(struct pollfd *fds, unsigned int nfds)
{
	int count = 0;
	unsigned int i;

	for (i = 0; i < nfds; i++)
	{
		unsigned int mask = fd_poll_mask(NULL, fds[i].fd) & ~POLL_BUSY_LOOP;

		if (mask & POLLNVAL)
			mask = 0;
		mask &= (unsigned int)(unsigned short)fds[i].events | POLLERR | POLLHUP;
		fds[i].revents = (short)mask;
		if (mask)
			count++;
	}
	return count;
}

void epoll_acquire(void *epoll_state)
{
	struct epoll_state *ep = epoll_state;

	refcount_inc(&ep->refs);
}

void epoll_release(void *epoll_state)
{
	struct epoll_state *ep = epoll_state;

	if (!refcount_dec_and_test(&ep->refs))
		return;
	kfree(ep->interest);
	kfree(ep);
}

DEFINE_FREE(epoll_put, struct epoll_state *, if (_T) epoll_release(_T))

/* The instance @epfd names, referenced, or NULL. */
static struct epoll_state *epoll_get_from_fd(int epfd)
{
	fd_entry_t *tab;

	if (!process_get_current() || epfd < 0 || epfd >= ir0_fd_span())
		return NULL;
	tab = process_fd_table(process_get_current());
	if (!tab || !tab[epfd].in_use || !tab[epfd].is_epoll || !tab[epfd].vfs_file)
		return NULL;
	epoll_acquire(tab[epfd].vfs_file);
	return (struct epoll_state *)tab[epfd].vfs_file;
}

int64_t sys_epoll_create1(int flags)
{
	struct epoll_state *ep;
	int fd;
	fd_entry_t *tab;

	(void)flags;
	if (!process_get_current())
		return -ESRCH;
	ep = kmalloc(sizeof(*ep));
	if (!ep)
		return -ENOMEM;
	memset(ep, 0, sizeof(*ep));
	refcount_set(&ep->refs, 1);
	mutex_init(&ep->mtx);

	fd = fd_alloc_lowest(3);
	tab = fd >= 0 ? process_fd_table(process_get_current()) : NULL;
	if (!tab)
	{
		epoll_release(ep);
		return fd < 0 ? fd : -ESRCH;
	}

	memset(&tab[fd], 0, sizeof(tab[fd]));
	tab[fd].in_use = true;
	tab[fd].is_epoll = true;
	tab[fd].vfs_file = ep;
	tab[fd].flags = 0;
	fd_slot_note_created(&tab[fd]);
	return fd;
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
		if (op == EPOLL_CTL_MOD)
		{
			ep->interest[i].events = ev->events;
			ep->interest[i].data = ev->data;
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
	ep->count++;
	return 0;
}

int64_t sys_epoll_ctl(int epfd, int op, int fd, struct epoll_event *event)
{
	struct epoll_state *ep __free(epoll_put) = NULL;
	struct epoll_event ev = { 0 };
	fd_entry_t *tab;
	int rc;

	ep = epoll_get_from_fd(epfd);
	if (!ep)
		return -EBADF;
	if (fd < 0 || fd >= ir0_fd_span())
		return -EBADF;
	tab = process_fd_table(process_get_current());
	if (!tab || !tab[fd].in_use)
		return -EBADF;
	if (fd == epfd)
		return -EINVAL;

	if (op == EPOLL_CTL_ADD || op == EPOLL_CTL_MOD)
	{
		if (!event || copy_from_user(&ev, event, sizeof(ev)) != 0)
			return -EFAULT;
	}

	mutex_lock(&ep->mtx);
	rc = epoll_modify(ep, op, fd, &ev);
	mutex_unlock(&ep->mtx);
	return rc;
}

/*
 * A copy of the watch list: epoll_ctl() from another task may grow or
 * reorder it while the caller sleeps.
 */
static int epoll_snapshot(struct epoll_state *ep, struct pollfd **pfds,
			  uint64_t **data, unsigned int *nfds)
{
	int ret = 0;
	int i;

	mutex_lock(&ep->mtx);
	if (ep->count > 0)
	{
		*pfds = kcalloc((size_t)ep->count, sizeof(**pfds));
		*data = kcalloc((size_t)ep->count, sizeof(**data));
		if (!*pfds || !*data)
			ret = -ENOMEM;
	}
	for (i = 0; ret == 0 && i < ep->count; i++)
	{
		(*pfds)[i].fd = ep->interest[i].fd;
		/* The poll events; the high bits are epoll flags (EPOLLET...). */
		(*pfds)[i].events = (short)(ep->interest[i].events & 0xFFFFu);
		(*data)[i] = ep->interest[i].data;
	}
	*nfds = (unsigned int)ep->count;
	mutex_unlock(&ep->mtx);
	return ret;
}

int64_t sys_epoll_wait(int epfd, struct epoll_event *events, int maxevents,
		       int timeout)
{
	struct epoll_state *ep __free(epoll_put) = NULL;
	struct pollfd *pfds __free(kfree) = NULL;
	uint64_t *data __free(kfree) = NULL;
	unsigned int nfds = 0;
	int ready;
	int out = 0;
	int rc;
	uint64_t expire;

	ep = epoll_get_from_fd(epfd);
	if (!ep)
		return -EBADF;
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

	rc = epoll_snapshot(ep, &pfds, &data, &nfds);
	if (rc != 0)
		return rc;
	if (nfds == 0)
		return 0;

	expire = (timeout < 0) ? (uint64_t)-1
			       : (clock_get_uptime_milliseconds() + (uint64_t)timeout);

	ready = epoll_check_ready(pfds, nfds);
	if (ready == 0 && timeout != 0)
	{
		if (signal_pending_set(process_get_current()) != 0)
			return -EINTR;
		/* Linux ep_poll(): a signal ends the wait with EINTR, never a restart. */
		ready = poll_wait_fds(pfds, nfds, expire, 1);
		if (ready < 0)
			return -EINTR;
	}

	for (unsigned int i = 0; i < nfds && out < maxevents; i++)
	{
		struct epoll_event ev;

		if (pfds[i].revents == 0)
			continue;
		/* EPOLL* event bits are the POLL* ones. */
		ev.events = (uint16_t)pfds[i].revents;
		ev.data = data[i];
		if (copy_to_user(&events[out], &ev, sizeof(ev)) != 0)
			return -EFAULT;
		out++;
	}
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
	io_temp_sigmask_end(applied, saved_mask);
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
			io_temp_sigmask_end(applied, saved_mask);
			return -EFAULT;
		}
		if (ts.tv_sec < 0 || ts.tv_nsec < 0 || ts.tv_nsec >= 1000000000L)
		{
			io_temp_sigmask_end(applied, saved_mask);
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
	io_temp_sigmask_end(applied, saved_mask);
	return ret;
}
