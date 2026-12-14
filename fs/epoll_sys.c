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
#include <ir0/poll.h>
#include <ir0/process.h>
#include <ir0/files_struct.h>
#include <ir0/kmem.h>
#include <ir0/time.h>
#include <ir0/clock.h>
#include <ir0/cpu.h>
#include <string.h>

#define EPOLL_CTL_ADD 1
#define EPOLL_CTL_DEL 2
#define EPOLL_CTL_MOD 3
#define EPOLLIN 0x001
#define EPOLLOUT 0x004
#define EPOLLERR 0x008
#define EPOLL_MAGIC 0x45504f4cu /* EPOL */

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
 * One instance per epoll_create1() call (Linux struct eventpoll), freed
 * once its last fd and waiter are gone. The watch list grows on demand:
 * Linux bounds instances by RLIMIT_NOFILE and watches by memory
 * (max_user_watches), so the only failures are EMFILE and ENOMEM.
 */
struct epoll_state
{
	uint32_t magic;
	int in_use;
	int refs;
	int waiters;
	int count;
	int cap;
	struct epoll_interest *interest;
};

static int epoll_check_ready(struct pollfd *fds, unsigned int nfds)
{
	int count = 0;
	unsigned int i;

	if (!process_get_current())
		return 0;
	for (i = 0; i < nfds; i++)
	{
		fds[i].revents = 0;
		if (fds[i].fd < 0)
			continue;
		if ((fds[i].events & POLLIN) &&
		    fd_can_read_for(process_get_current(), fds[i].fd))
			fds[i].revents |= POLLIN;
		if ((fds[i].events & POLLOUT) &&
		    fd_can_write_for(process_get_current(), fds[i].fd))
			fds[i].revents |= POLLOUT;
		if (fds[i].revents)
			count++;
	}
	return count;
}

static struct epoll_state *epoll_from_fd(int epfd)
{
	fd_entry_t *tab;

	if (!process_get_current() || epfd < 0 || epfd >= ir0_fd_span())
		return NULL;
	tab = process_fd_table(process_get_current());
	if (!tab || !tab[epfd].in_use || !tab[epfd].is_epoll || !tab[epfd].vfs_file)
		return NULL;
	return (struct epoll_state *)tab[epfd].vfs_file;
}

static int epoll_state_live(const struct epoll_state *ep)
{
	if (!ep)
		return 0;
	return ep->magic == EPOLL_MAGIC && ep->in_use;
}

static void epoll_try_destroy(struct epoll_state *ep)
{
	unsigned long irq_flags;
	int destroy;

	if (!epoll_state_live(ep))
		return;

	irq_flags = irq_save();
	destroy = (ep->refs == 0 && ep->waiters == 0 && ep->in_use);
	if (destroy)
		ep->in_use = 0;
	irq_restore(irq_flags);

	if (!destroy)
		return;

	kfree(ep->interest);
	ep->magic = 0;
	kfree(ep);
}

static int epoll_wait_enter(struct epoll_state *ep)
{
	unsigned long irq_flags;

	if (!epoll_state_live(ep))
		return -1;

	irq_flags = irq_save();
	if (!ep->in_use)
	{
		irq_restore(irq_flags);
		return -1;
	}
	ep->waiters++;
	irq_restore(irq_flags);
	return 0;
}

static void epoll_wait_leave(struct epoll_state *ep)
{
	unsigned long irq_flags;

	if (!epoll_state_live(ep))
		return;

	irq_flags = irq_save();
	if (ep->waiters > 0)
		ep->waiters--;
	irq_restore(irq_flags);
	epoll_try_destroy(ep);
}

void epoll_acquire(void *epoll_state)
{
	struct epoll_state *ep = (struct epoll_state *)epoll_state;
	unsigned long irq_flags;

	if (!epoll_state_live(ep))
		return;

	irq_flags = irq_save();
	ep->refs++;
	irq_restore(irq_flags);
}

void epoll_release(void *epoll_state)
{
	struct epoll_state *ep = (struct epoll_state *)epoll_state;
	unsigned long irq_flags;
	int last;

	if (!epoll_state_live(ep))
		return;

	irq_flags = irq_save();
	if (ep->refs <= 0)
	{
		irq_restore(irq_flags);
		return;
	}
	ep->refs--;
	last = (ep->refs == 0);
	irq_restore(irq_flags);

	if (!last)
		return;

	epoll_try_destroy(ep);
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
	ep->magic = EPOLL_MAGIC;
	ep->in_use = 1;

	fd = fd_alloc_lowest(3);
	tab = fd >= 0 ? process_fd_table(process_get_current()) : NULL;
	if (!tab)
	{
		epoll_try_destroy(ep);
		return fd < 0 ? fd : -ESRCH;
	}

	ep->refs = 1;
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

int64_t sys_epoll_ctl(int epfd, int op, int fd, struct epoll_event *event)
{
	struct epoll_state *ep;
	struct epoll_event ev;
	fd_entry_t *tab;
	int rc;

	ep = epoll_from_fd(epfd);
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
			ep->interest[i].events = ev.events;
			ep->interest[i].data = ev.data;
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
	ep->interest[ep->count].events = ev.events;
	ep->interest[ep->count].data = ev.data;
	ep->count++;
	return 0;
}

int64_t sys_epoll_wait(int epfd, struct epoll_event *events, int maxevents,
		       int timeout)
{
	struct epoll_state *ep;
	struct pollfd *pfds __free(kfree) = NULL;
	uint64_t *data __free(kfree) = NULL;
	unsigned int nfds = 0;
	int ready;
	int out = 0;
	uint64_t expire;

	ep = epoll_from_fd(epfd);
	if (!ep)
		return -EBADF;
	if (epoll_wait_enter(ep) != 0)
		return -EBADF;
	if (maxevents <= 0)
	{
		epoll_wait_leave(ep);
		return -EINVAL;
	}
	/*
	 * Linux do_epoll_wait(): a buffer outside userspace is EFAULT before
	 * the wait; the events are copied out only once some are ready.
	 */
	if (!events ||
	    !access_ok(events,
		       (size_t)maxevents * sizeof(struct epoll_event)))
	{
		epoll_wait_leave(ep);
		return -EFAULT;
	}

	/*
	 * A snapshot of the watch list: epoll_ctl() from another task may
	 * grow or reorder it while this one sleeps.
	 */
	if (ep->count > 0)
	{
		pfds = kcalloc((size_t)ep->count, sizeof(*pfds));
		data = kcalloc((size_t)ep->count, sizeof(*data));
		if (!pfds || !data)
		{
			epoll_wait_leave(ep);
			return -ENOMEM;
		}
	}
	for (int i = 0; i < ep->count; i++)
	{
		pfds[nfds].fd = ep->interest[i].fd;
		pfds[nfds].events = 0;
		if (ep->interest[i].events & EPOLLIN)
			pfds[nfds].events |= POLLIN;
		if (ep->interest[i].events & EPOLLOUT)
			pfds[nfds].events |= POLLOUT;
		pfds[nfds].revents = 0;
		data[nfds] = ep->interest[i].data;
		nfds++;
	}

	if (nfds == 0)
	{
		epoll_wait_leave(ep);
		return 0;
	}

	expire = (timeout < 0) ? (uint64_t)-1
			       : (clock_get_uptime_milliseconds() + (uint64_t)timeout);

	for (;;)
	{
		ready = epoll_check_ready(pfds, nfds);
		if (ready > 0 || timeout == 0)
			break;
		if (timeout >= 0 && expire != (uint64_t)-1 &&
		    clock_get_uptime_milliseconds() >= expire)
			break;
		if (signal_pending_set(process_get_current()) != 0)
		{
			epoll_wait_leave(ep);
			return -EINTR;
		}
		{
			int64_t ret = syscall_sleep_ms_locked(50);

			if (ret < 0)
			{
				epoll_wait_leave(ep);
				/* Linux ep_poll(): EINTR, never a restart. */
				return ret == -ERESTARTSYS ? -EINTR : ret;
			}
		}
	}

	for (unsigned int i = 0; i < nfds && out < maxevents; i++)
	{
		struct epoll_event ev;

		if (pfds[i].revents == 0)
			continue;
		ev.events = 0;
		if (pfds[i].revents & POLLIN)
			ev.events |= EPOLLIN;
		if (pfds[i].revents & POLLOUT)
			ev.events |= EPOLLOUT;
		if (pfds[i].revents & POLLERR)
			ev.events |= EPOLLERR;
		ev.data = data[i];
		if (copy_to_user(&events[out], &ev, sizeof(ev)) != 0)
		{
			epoll_wait_leave(ep);
			return -EFAULT;
		}
		out++;
	}
	epoll_wait_leave(ep);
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
