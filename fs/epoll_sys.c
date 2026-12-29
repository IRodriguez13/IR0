/**
 * IR0 Kernel — Core system software
 * Copyright (C) 2026  Iván Rodriguez
 *
 * This file is part of the IR0 Operating System.
 * Distributed under the terms of the GNU General Public License v3.0.
 * See the LICENSE file in the project root for full license information.
 *
 * File: epoll_sys.c
 * Description: epoll_create1/ctl/wait with a ready list (Linux
 *              fs/eventpoll.c), and pselect6.
 */

/* SPDX-License-Identifier: GPL-3.0-only */

#include "epoll_syscalls.h"
#include "syscalls_glue.h"
#include <ir0/eventpoll.h>
#include <ir0/kmem.h>
#include <ir0/poll.h>
#include <ir0/clock.h>
#include <ir0/compat.h>
#include <ir0/time_user.h>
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
/* Linux EPOLLEXCLUSIVE_OK_BITS: what an exclusive watch may ask for. */
#define EP_INOUT_BITS	(POLLIN | POLLOUT)
#define EP_EXCLUSIVE_OK_BITS \
	(EP_INOUT_BITS | POLLERR | POLLHUP | EPOLLWAKEUP | EPOLLET | EPOLLEXCLUSIVE)
/* The structure around a list node (Linux container_of()). */
#define ep_entry(node, type, member) \
	((type *)((char *)(node) - offsetof(type, member)))

struct epoll_event
{
	uint32_t events;
	uint64_t data;
} __attribute__((packed));

/* A node of a circular list; a node on no list points at itself. */
struct ep_node
{
	struct ep_node *next;
	struct ep_node *prev;
};

/*
 * One instance per epoll_create1() call (Linux struct eventpoll), freed with
 * its open file. Its watches are on @items under @mtx; the ones whose file
 * woke since they were last looked at are on @rdllist under @lock (Linux
 * rdllist), so a wait looks only at those. A watch whose file never wakes
 * it, or changes without a wake (POLL_BUSY_LOOP), is on @polled and looked
 * at by every wait. Linux bounds instances by RLIMIT_NOFILE and watches by
 * memory, so the only failures are EMFILE and ENOMEM.
 */
struct eventpoll
{
	struct mutex mtx;
	ir0_spinlock_t lock;
	struct ep_node items;
	struct ep_node rdllist;
	struct ep_node polled;
	/* epoll_wait(2) callers and pollers of the epoll file sleep here. */
	wait_queue_head_t wq;
};

/* A queue a watch's file names, and the entry that tells the watch. */
struct ep_pwq
{
	struct wait_queue_entry we;
	wait_queue_head_t *whead;
	struct epitem *epi;
	struct ep_pwq *next;
};

/*
 * One watch (Linux struct epitem): a file and the descriptor it was added
 * by. It lives until EPOLL_CTL_DEL, the release of its file or that of
 * its epoll instance. @events is read by the wake callback under ep->lock
 * and written under both ep->mtx and ep->lock.
 */
struct epitem
{
	struct eventpoll *ep;
	struct file *file;
	int fd;
	uint32_t events;
	uint64_t data;
	struct ep_node item;	/* on ep->items */
	struct ep_node rdl;	/* on ep->rdllist, or a wait's list, under ep->lock */
	struct ep_node pl;	/* on ep->polled */
	struct epitem *f_next;	/* the next watch of @file */
	struct ep_pwq *pwqs;
	bool nowake;		/* no queue of its file tells this watch */
	bool busy;		/* its file changes without a wake */
	bool nomem;		/* a queue could not be named */
	/* Watches looked at by every wait, for EPOLLET: what the last report
	 * told and the wakes of the file's queues then. */
	uint32_t seen;
	unsigned int seq;
};

/*
 * The table epoll looks at a watched file with: it counts the queues the
 * file's ->poll() names and their wakes, and passes them on to the
 * poller's own table (Linux ep_item_poll() of a nested epoll file).
 */
struct ep_probe
{
	poll_table pt;
	poll_table *outer;
	unsigned int queues;
	unsigned int seq;
};

/*
 * A watch looked at by every wait, as a poller sees it: its file, held,
 * and what EPOLLET compares (struct epitem).
 */
struct ep_look
{
	struct file *file;
	uint32_t events;
	uint32_t seen;
	unsigned int seq;
};

/* The table EPOLL_CTL_ADD looks at a new watch with (Linux ep_pqueue). */
struct ep_pqueue
{
	poll_table pt;
	struct epitem *epi;
};

/*
 * Serializes the release of a watched file against that of an epoll
 * instance (Linux epmutex), and the additions of epoll descriptors, whose
 * nesting it checks (Linux epnested_mutex). Taken before any ep->mtx.
 */
static DEFINE_MUTEX(epmutex);
/* The watches of each file (file->f_ep, epitem->f_next). */
static ir0_spinlock_t ep_files_lock = IR0_SPINLOCK_INIT(IR0_LOCK_SUBSYS);

static void ep_node_init(struct ep_node *n)
{
	n->next = n;
	n->prev = n;
}

static bool ep_node_linked(const struct ep_node *n)
{
	return n->next != n;
}

static void ep_node_del(struct ep_node *n)
{
	n->prev->next = n->next;
	n->next->prev = n->prev;
	ep_node_init(n);
}

static void ep_node_add_tail(struct ep_node *n, struct ep_node *head)
{
	n->prev = head->prev;
	n->next = head;
	head->prev->next = n;
	head->prev = n;
}

static void ep_node_add_head(struct ep_node *n, struct ep_node *head)
{
	ep_node_add_tail(n, head->next);
}

/* Move every node of @from to the front of @to; @from ends empty. */
static void ep_node_splice_head(struct ep_node *from, struct ep_node *to)
{
	if (!ep_node_linked(from))
		return;
	from->prev->next = to->next;
	to->next->prev = from->prev;
	to->next = from->next;
	from->next->prev = to;
	ep_node_init(from);
}

/* The events a watch of @events asks for, and the ones always reported. */
static uint32_t ep_wanted(uint32_t events)
{
	return (events & 0xFFFFu) | POLLERR | POLLHUP;
}

/* EPOLLONESHOT fired, or no event asked: nothing is reported. */
static bool ep_disarmed(const struct epitem *epi)
{
	return !(epi->events & ~EP_PRIVATE_BITS);
}

/*
 * Linux ep_poll_callback(): a queue of the watch's file woke with @key
 * (0: any event). The watch goes on the ready list and the waiters of the
 * instance wake. Runs under that queue's lock, maybe in an interrupt.
 * Nonzero for an exclusive watch that woke a waiter of the instance: the
 * wake of the file stops here.
 */
static int ep_poll_callback(struct wait_queue_entry *we, unsigned int key)
{
	struct ep_pwq *pwq = ep_entry(we, struct ep_pwq, we);
	struct epitem *epi = pwq->epi;
	struct eventpoll *ep = epi->ep;
	unsigned long flags = ir0_spin_lock_irqsave(&ep->lock);
	bool wake = false;
	int ewake = 0;

	if (!ep_disarmed(epi) && (!key || (key & ep_wanted(epi->events))))
	{
		if (!ep_node_linked(&epi->rdl))
			ep_node_add_tail(&epi->rdl, &ep->rdllist);
		wake = true;
	}
	ir0_spin_unlock_irqrestore(&ep->lock, flags);
	/* Linux: only a wake for what the watch asks reaches no one else. */
	if (wake && ep->wq.head && (epi->events & EPOLLEXCLUSIVE))
	{
		unsigned int io = key & EP_INOUT_BITS;

		ewake = !io || (io != EP_INOUT_BITS && (epi->events & io));
	}
	if (wake)
		wake_up(&ep->wq);
	return ewake;
}

/* Linux ep_ptable_queue_proc(): the new watch hears @wq's wakes. */
static void ep_ptable_queue_proc(struct file *f, wait_queue_head_t *wq, poll_table *pt)
{
	struct epitem *epi = ((struct ep_pqueue *)pt)->epi;
	struct ep_pwq *pwq;

	(void)f;
	pwq = kmalloc(sizeof(*pwq));
	if (!pwq)
	{
		epi->nomem = true;
		return;
	}
	init_waitqueue_entry(&pwq->we, NULL);
	pwq->we.func = ep_poll_callback;
	pwq->whead = wq;
	pwq->epi = epi;
	pwq->next = epi->pwqs;
	epi->pwqs = pwq;
	if (epi->events & EPOLLEXCLUSIVE)
		add_wait_queue_exclusive(wq, &pwq->we);
	else
		add_wait_queue(wq, &pwq->we);
}

static void ep_probe_queue(struct file *f, wait_queue_head_t *wq, poll_table *pt)
{
	struct ep_probe *p = (struct ep_probe *)pt;

	p->queues++;
	p->seq += wq->seq;
	poll_wait(f, wq, p->outer);
}

/*
 * The events of @f now, with POLL_BUSY_LOOP; @outer (or NULL) is the table
 * of a poller that sleeps on the file's queues too, and holds @f.
 */
static unsigned int ep_file_poll(struct file *f, poll_table *outer,
				 struct ep_probe *probe)
{
	*probe = (struct ep_probe){ .pt = { ._qproc = ep_probe_queue }, .outer = outer };
	return file_poll(f, &probe->pt);
}

/*
 * A watch looked at by every wait: what it reports for @mask (Linux
 * semantics: level, or for EPOLLET an event not told yet or a wake of its
 * file since the last report).
 */
static uint32_t ep_polled_revents(const struct ep_look *w, unsigned int mask,
				  const struct ep_probe *probe)
{
	uint32_t rev = mask & ep_wanted(w->events);

	if ((w->events & EPOLLET) && !(rev & ~w->seen) &&
	    (!probe->queues || probe->seq == w->seq))
		return 0;
	return rev;
}

/*
 * ep->mtx held: the watches looked at by every wait, each file held, so
 * a poller looks at them and sleeps on their queues without ep->mtx (its
 * queue entries hold the files; the last reference may go only once
 * ep->mtx is free, as the release of a watched file takes it). NULL with
 * *@n 0 when there are none, or when memory is short (*@n 1).
 */
static struct ep_look *ep_polled_get(struct eventpoll *ep, unsigned int *n)
{
	struct ep_look *v;
	struct ep_node *node;
	unsigned int count = 0;

	*n = 0;
	for (node = ep->polled.next; node != &ep->polled; node = node->next)
		count++;
	if (!count)
		return NULL;
	v = kcalloc(count, sizeof(*v));
	if (!v)
	{
		*n = 1;
		return NULL;
	}
	for (node = ep->polled.next; node != &ep->polled; node = node->next)
	{
		struct epitem *epi = ep_entry(node, struct epitem, pl);

		/* A file being released loses its watch once ep->mtx is free. */
		if (ep_disarmed(epi) || !get_file_active(epi->file))
			continue;
		v[*n] = (struct ep_look){ .file = epi->file, .events = epi->events,
					  .seen = epi->seen, .seq = epi->seq };
		(*n)++;
	}
	return v;
}

/*
 * Without ep->mtx: how many of the @n watches of @v (ep_polled_get())
 * would be reported; @pt sleeps on their queues. Puts @v.
 */
static int ep_polled_look(struct ep_look *v, unsigned int n, poll_table *pt)
{
	int ready = 0;
	unsigned int i;

	if (!v)
	{
		/* No memory for the copy: look again on the next tick. */
		if (n)
			pt->busy = 1;
		return 0;
	}
	for (i = 0; i < n; i++)
	{
		struct ep_probe probe;
		unsigned int mask = ep_file_poll(v[i].file, pt, &probe);

		if ((mask & POLL_BUSY_LOOP) || probe.pt.busy)
			pt->busy = 1;
		if (ep_polled_revents(&v[i], mask, &probe))
			ready++;
		fput(v[i].file);
	}
	kfree(v);
	return ready;
}

/* ep->mtx held: @epi is looked at by every wait, or not. */
static void ep_set_polled(struct eventpoll *ep, struct epitem *epi, bool busy)
{
	bool was = ep_node_linked(&epi->pl);
	bool now;

	epi->busy = busy;
	now = epi->nowake || epi->busy;
	if (now && !was)
		ep_node_add_tail(&epi->pl, &ep->polled);
	else if (!now && was)
	{
		unsigned long flags;

		ep_node_del(&epi->pl);
		/* Its next change wakes it; until then the ready list keeps it. */
		flags = ir0_spin_lock_irqsave(&ep->lock);
		if (!ep_node_linked(&epi->rdl))
			ep_node_add_tail(&epi->rdl, &ep->rdllist);
		ir0_spin_unlock_irqrestore(&ep->lock, flags);
	}
}

/* ep->mtx held: put @epi on the ready list and wake the waiters. */
static void ep_make_ready(struct eventpoll *ep, struct epitem *epi)
{
	unsigned long flags = ir0_spin_lock_irqsave(&ep->lock);

	if (!ep_node_linked(&epi->rdl))
		ep_node_add_tail(&epi->rdl, &ep->rdllist);
	ir0_spin_unlock_irqrestore(&ep->lock, flags);
	wake_up(&ep->wq);
}

/* Linux ep_remove(): ep->mtx held. The file still exists. */
static void ep_remove(struct eventpoll *ep, struct epitem *epi)
{
	struct epitem **pp;
	unsigned long flags;

	while (epi->pwqs)
	{
		struct ep_pwq *pwq = epi->pwqs;

		epi->pwqs = pwq->next;
		remove_wait_queue(pwq->whead, &pwq->we);
		kfree(pwq);
	}
	flags = ir0_spin_lock_irqsave(&ep_files_lock);
	for (pp = &epi->file->f_ep; *pp; pp = &(*pp)->f_next)
	{
		if (*pp == epi)
		{
			*pp = epi->f_next;
			break;
		}
	}
	ir0_spin_unlock_irqrestore(&ep_files_lock, flags);
	flags = ir0_spin_lock_irqsave(&ep->lock);
	if (ep_node_linked(&epi->rdl))
		ep_node_del(&epi->rdl);
	ir0_spin_unlock_irqrestore(&ep->lock, flags);
	if (ep_node_linked(&epi->pl))
		ep_node_del(&epi->pl);
	ep_node_del(&epi->item);
	kfree(epi);
}

static struct epitem *ep_find(struct eventpoll *ep, struct file *f, int fd)
{
	struct ep_node *n;

	for (n = ep->items.next; n != &ep->items; n = n->next)
	{
		struct epitem *epi = ep_entry(n, struct epitem, item);

		if (epi->file == f && epi->fd == fd)
			return epi;
	}
	return NULL;
}

/*
 * Linux ep_insert(): ep->mtx held. The watch hears the queues its file
 * names; an epoll file is looked at by every wait instead, so a wake never
 * runs another instance's callback under a queue lock.
 */
static int ep_insert(struct eventpoll *ep, const struct epoll_event *ev,
		     struct file *f, int fd)
{
	struct epitem *epi = kmalloc(sizeof(*epi));
	struct ep_pqueue epq;
	struct ep_probe probe;
	unsigned long flags;
	unsigned int mask;

	if (!epi)
		return -ENOMEM;
	memset(epi, 0, sizeof(*epi));
	epi->ep = ep;
	epi->file = f;
	epi->fd = fd;
	epi->events = ev->events;
	epi->data = ev->data;
	ep_node_init(&epi->item);
	ep_node_init(&epi->rdl);
	ep_node_init(&epi->pl);
	if (file_is(f, FILE_EPOLL))
	{
		epi->nowake = true;
		mask = ep_file_poll(epi->file, NULL, &probe);
	}
	else
	{
		epq = (struct ep_pqueue){ .pt = { ._qproc = ep_ptable_queue_proc }, .epi = epi };
		mask = file_poll(f, &epq.pt);
		epi->nowake = !epi->pwqs;
	}
	ep_node_add_tail(&epi->item, &ep->items);
	flags = ir0_spin_lock_irqsave(&ep_files_lock);
	epi->f_next = f->f_ep;
	f->f_ep = epi;
	ir0_spin_unlock_irqrestore(&ep_files_lock, flags);
	if (epi->nomem)
	{
		ep_remove(ep, epi);
		return -ENOMEM;
	}
	ep_set_polled(ep, epi, (mask & POLL_BUSY_LOOP) != 0);
	if ((mask & ep_wanted(epi->events)) && !ep_disarmed(epi))
		ep_make_ready(ep, epi);
	return 0;
}

/* Linux ep_modify(): a ready watch is reported again, edge or not. */
static void ep_modify(struct eventpoll *ep, struct epitem *epi,
		      const struct epoll_event *ev)
{
	struct ep_probe probe;
	unsigned long flags;
	unsigned int mask;

	flags = ir0_spin_lock_irqsave(&ep->lock);
	epi->events = ev->events;
	epi->data = ev->data;
	ir0_spin_unlock_irqrestore(&ep->lock, flags);
	epi->seen = 0;
	mask = ep_file_poll(epi->file, NULL, &probe);
	ep_set_polled(ep, epi, (mask & POLL_BUSY_LOOP) != 0);
	if ((mask & ep_wanted(epi->events)) && !ep_disarmed(epi))
		ep_make_ready(ep, epi);
}

/*
 * Linux ep_loop_check(): adding @target to @origin closes no cycle and
 * nests no deeper than EP_MAX_NESTS. epmutex held.
 */
static int epoll_loop_check(struct file *origin, struct file *target, int depth)
{
	struct eventpoll *ep = target->private_data;
	struct ep_node *n;
	int rc = 0;

	if (depth > EP_MAX_NESTS)
		return -ELOOP;
	mutex_lock(&ep->mtx);
	for (n = ep->items.next; rc == 0 && n != &ep->items; n = n->next)
	{
		struct file *f = ep_entry(n, struct epitem, item)->file;

		if (file_is(f, FILE_EPOLL))
			rc = f == origin ? -ELOOP : epoll_loop_check(origin, f, depth + 1);
	}
	mutex_unlock(&ep->mtx);
	return rc;
}

int64_t sys_epoll_ctl(int epfd, int op, int fd, struct epoll_event *event)
{
	struct file *epf __free(fput) = fget(epfd);
	struct file *f __free(fput) = fget(fd);
	struct eventpoll *ep;
	struct epoll_event ev = { 0 };
	struct epitem *epi;
	bool nested;
	int rc = 0;

	/* Linux order: the event, both descriptors, then what they are. */
	if (op != EPOLL_CTL_DEL && copy_from_user(&ev, event, sizeof(ev)) != 0)
		return -EFAULT;
	if (!epf || !f)
		return -EBADF;
	if (!file_is(epf, FILE_EPOLL) || f == epf)
		return -EINVAL;
	if (op != EPOLL_CTL_ADD && op != EPOLL_CTL_DEL && op != EPOLL_CTL_MOD)
		return -EINVAL;
	/* Linux do_epoll_ctl(): an exclusive watch is added once, as it is. */
	if (op != EPOLL_CTL_DEL && (ev.events & EPOLLEXCLUSIVE) &&
	    (op == EPOLL_CTL_MOD || file_is(f, FILE_EPOLL) ||
	     (ev.events & ~EP_EXCLUSIVE_OK_BITS)))
		return -EINVAL;
	ep = epf->private_data;
	nested = op == EPOLL_CTL_ADD && file_is(f, FILE_EPOLL);
	if (nested)
	{
		mutex_lock(&epmutex);
		rc = epoll_loop_check(epf, f, 1);
		if (rc != 0)
		{
			mutex_unlock(&epmutex);
			return rc;
		}
	}
	mutex_lock(&ep->mtx);
	epi = ep_find(ep, f, fd);
	if (op == EPOLL_CTL_ADD)
	{
		/* Linux do_epoll_ctl(): ERR and HUP are always reported. */
		ev.events |= POLLERR | POLLHUP;
		rc = epi ? -EEXIST : ep_insert(ep, &ev, f, fd);
	}
	else if (!epi)
		rc = -ENOENT;
	else if (op == EPOLL_CTL_DEL)
		ep_remove(ep, epi);
	else if (epi->events & EPOLLEXCLUSIVE)
		rc = -EINVAL;
	else
	{
		/* Linux do_epoll_ctl(): ERR and HUP are always reported. */
		ev.events |= POLLERR | POLLHUP;
		ep_modify(ep, epi, &ev);
	}
	mutex_unlock(&ep->mtx);
	if (nested)
		mutex_unlock(&epmutex);
	return rc;
}

void eventpoll_release_file(struct file *f)
{
	mutex_lock(&epmutex);
	for (;;)
	{
		unsigned long flags = ir0_spin_lock_irqsave(&ep_files_lock);
		struct eventpoll *ep = f->f_ep ? f->f_ep->ep : NULL;

		ir0_spin_unlock_irqrestore(&ep_files_lock, flags);
		if (!ep)
			break;
		/* epmutex keeps @ep; its mutex keeps its watches of @f. */
		mutex_lock(&ep->mtx);
		for (;;)
		{
			struct epitem *epi;

			flags = ir0_spin_lock_irqsave(&ep_files_lock);
			for (epi = f->f_ep; epi && epi->ep != ep; epi = epi->f_next)
				;
			ir0_spin_unlock_irqrestore(&ep_files_lock, flags);
			if (!epi)
				break;
			ep_remove(ep, epi);
		}
		mutex_unlock(&ep->mtx);
	}
	mutex_unlock(&epmutex);
}

static void epoll_release(struct file *f)
{
	struct eventpoll *ep = f->private_data;

	mutex_lock(&epmutex);
	mutex_lock(&ep->mtx);
	while (ep_node_linked(&ep->items))
		ep_remove(ep, ep_entry(ep->items.next, struct epitem, item));
	mutex_unlock(&ep->mtx);
	mutex_unlock(&epmutex);
	kfree(ep);
}

/*
 * ep->mtx held: whether a watch of the ready list would be reported now,
 * without telling it (Linux ep_read_events_proc()). Those no longer
 * ready leave the list.
 */
static bool ep_rdllist_ready(struct eventpoll *ep)
{
	struct ep_node keep;
	struct ep_node tx;
	unsigned long flags;
	bool ready = false;

	ep_node_init(&keep);
	ep_node_init(&tx);
	flags = ir0_spin_lock_irqsave(&ep->lock);
	ep_node_splice_head(&ep->rdllist, &tx);
	ir0_spin_unlock_irqrestore(&ep->lock, flags);
	while (!ready && ep_node_linked(&tx))
	{
		struct epitem *epi;
		struct ep_probe probe;
		unsigned int mask;

		flags = ir0_spin_lock_irqsave(&ep->lock);
		epi = ep_entry(tx.next, struct epitem, rdl);
		ep_node_del(&epi->rdl);
		ir0_spin_unlock_irqrestore(&ep->lock, flags);
		if (ep_disarmed(epi) || ep_node_linked(&epi->pl))
			continue;
		mask = ep_file_poll(epi->file, NULL, &probe);
		if (!(mask & ep_wanted(epi->events)))
			continue;
		ready = true;
		flags = ir0_spin_lock_irqsave(&ep->lock);
		if (!ep_node_linked(&epi->rdl))
			ep_node_add_tail(&epi->rdl, &keep);
		ir0_spin_unlock_irqrestore(&ep->lock, flags);
	}
	flags = ir0_spin_lock_irqsave(&ep->lock);
	ep_node_splice_head(&tx, &ep->rdllist);
	ep_node_splice_head(&keep, &ep->rdllist);
	ir0_spin_unlock_irqrestore(&ep->lock, flags);
	return ready;
}

/*
 * Linux ep_eventpoll_poll(): readable when epoll_wait(2) would return. A
 * poller sleeps on the instance's queue and on those of the watches
 * looked at by every wait.
 */
static unsigned int epoll_poll(struct file *f, poll_table *pt)
{
	struct eventpoll *ep = f->private_data;
	poll_table none = { 0 };
	struct ep_look *v;
	unsigned int n;
	bool ready;

	poll_wait(f, &ep->wq, pt);
	mutex_lock(&ep->mtx);
	ready = ep_rdllist_ready(ep);
	v = ep_polled_get(ep, &n);
	mutex_unlock(&ep->mtx);
	if (ep_polled_look(v, n, pt ? pt : &none))
		ready = true;
	return ready ? POLL_READABLE : 0;
}

/* One line per watch (Linux ep_show_fdinfo(), without the target's pos/ino). */
static int epoll_show_fdinfo(struct file *f, char *buf, size_t count)
{
	struct eventpoll *ep = f->private_data;
	struct ep_node *n;
	size_t off = 0;

	mutex_lock(&ep->mtx);
	for (n = ep->items.next; n != &ep->items && off + 1 < count; n = n->next)
	{
		struct epitem *epi = ep_entry(n, struct epitem, item);
		int len = snprintf(buf + off, count - off,
				   "tfd: %8d events: %8x data: %16llx\n",
				   epi->fd, epi->events, (unsigned long long)epi->data);

		if (len < 0)
			break;
		off += (size_t)len;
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
	static const wait_queue_head_t wq_init = WAIT_QUEUE_HEAD_INIT_LEVEL(IR0_LOCK_EPOLL);
	static const ir0_spinlock_t lock_init = IR0_SPINLOCK_INIT(IR0_LOCK_EPOLL);
	struct eventpoll *ep;
	int fd;

	if (flags & ~O_CLOEXEC)
		return -EINVAL;
	ep = kmalloc(sizeof(*ep));
	if (!ep)
		return -ENOMEM;
	memset(ep, 0, sizeof(*ep));
	mutex_init(&ep->mtx);
	ep->lock = lock_init;
	ep->wq = wq_init;
	ep_node_init(&ep->items);
	ep_node_init(&ep->rdllist);
	ep_node_init(&ep->polled);
	fd = anon_file_getfd(&epoll_fops, ep, O_RDWR | flags);
	if (fd < 0)
		kfree(ep);
	return fd;
}

/* epoll_create(2): @size is a hint that only has to be positive. */
int64_t sys_epoll_create(int size)
{
	return size > 0 ? sys_epoll_create1(0) : -EINVAL;
}

/* Tell one event; false when the buffer faults. */
static bool ep_put_event(struct epoll_event *uevents, int out, uint32_t revents,
			 uint64_t data)
{
	/* EPOLL* event bits are the POLL* ones. */
	struct epoll_event ev = { .events = revents, .data = data };

	return copy_to_user(&uevents[out], &ev, sizeof(ev)) == 0;
}

/*
 * Linux ep_send_events(): ep->mtx held. Up to @maxevents events of the
 * watches looked at by every wait, then of the ready list; a level watch
 * told goes back to the tail of the ready list, an edge one waits for the
 * next wake of its file, a one-shot one for EPOLL_CTL_MOD. The count, or
 * -EFAULT when the first one faults.
 */
static int ep_send_events(struct eventpoll *ep, struct epoll_event *uevents,
			  int maxevents)
{
	struct ep_node tx;
	struct ep_node *n;
	unsigned long flags;
	int out = 0;
	bool more;

	for (n = ep->polled.next; n != &ep->polled && out < maxevents;)
	{
		struct epitem *epi = ep_entry(n, struct epitem, pl);
		struct ep_probe probe;
		struct ep_look w;
		unsigned int mask;
		uint32_t rev;

		n = n->next;
		if (ep_disarmed(epi))
			continue;
		mask = ep_file_poll(epi->file, NULL, &probe);
		if (epi->busy && !(mask & POLL_BUSY_LOOP))
		{
			/* Back on the ready list, which this call reads next. */
			ep_set_polled(ep, epi, false);
			if (!epi->nowake)
				continue;
		}
		w = (struct ep_look){ .events = epi->events, .seen = epi->seen,
				      .seq = epi->seq };
		rev = ep_polled_revents(&w, mask, &probe);
		if (!rev)
			continue;
		if (!ep_put_event(uevents, out, rev, epi->data))
			return out ? out : -EFAULT;
		out++;
		epi->seen = rev;
		epi->seq = probe.seq;
		if (epi->events & EPOLLONESHOT)
		{
			flags = ir0_spin_lock_irqsave(&ep->lock);
			epi->events &= EP_PRIVATE_BITS;
			ir0_spin_unlock_irqrestore(&ep->lock, flags);
		}
	}
	ep_node_init(&tx);
	flags = ir0_spin_lock_irqsave(&ep->lock);
	ep_node_splice_head(&ep->rdllist, &tx);
	ir0_spin_unlock_irqrestore(&ep->lock, flags);
	while (out < maxevents && ep_node_linked(&tx))
	{
		struct epitem *epi;
		struct ep_probe probe;
		unsigned int mask;
		uint32_t rev;

		/* Off every list while looked at: a wake meanwhile requeues it. */
		flags = ir0_spin_lock_irqsave(&ep->lock);
		epi = ep_entry(tx.next, struct epitem, rdl);
		ep_node_del(&epi->rdl);
		ir0_spin_unlock_irqrestore(&ep->lock, flags);
		if (ep_disarmed(epi) || ep_node_linked(&epi->pl))
			continue;
		mask = ep_file_poll(epi->file, NULL, &probe);
		if (mask & POLL_BUSY_LOOP)
		{
			/* Looked at by every wait from now on, this one included. */
			ep_set_polled(ep, epi, true);
		}
		rev = mask & ep_wanted(epi->events);
		if (!rev)
			continue;
		if (!ep_put_event(uevents, out, rev, epi->data))
		{
			flags = ir0_spin_lock_irqsave(&ep->lock);
			if (!ep_node_linked(&epi->rdl))
				ep_node_add_head(&epi->rdl, &tx);
			ir0_spin_unlock_irqrestore(&ep->lock, flags);
			if (!out)
				out = -EFAULT;
			break;
		}
		out++;
		epi->seen = rev;
		epi->seq = probe.seq;
		flags = ir0_spin_lock_irqsave(&ep->lock);
		if (epi->events & EPOLLONESHOT)
			epi->events &= EP_PRIVATE_BITS;
		else if (!(epi->events & EPOLLET) && !ep_node_linked(&epi->rdl))
			ep_node_add_tail(&epi->rdl, &ep->rdllist);
		ir0_spin_unlock_irqrestore(&ep->lock, flags);
	}
	flags = ir0_spin_lock_irqsave(&ep->lock);
	ep_node_splice_head(&tx, &ep->rdllist);
	more = ep_node_linked(&ep->rdllist);
	ir0_spin_unlock_irqrestore(&ep->lock, flags);
	/* Linux ep_done_scan(): what is still ready goes to the next waiter. */
	if (more && ep->wq.head)
		wake_up(&ep->wq);
	return out;
}

/*
 * What an epoll_wait(2) caller sleeps until (Linux ep_events_available()):
 * a watch on the ready list, or one looked at by every wait that would be
 * reported. The caller sleeps on the instance's queue and on theirs.
 */
static int ep_wait_ready(void *arg, poll_table *pt)
{
	struct file *epf = arg;
	struct eventpoll *ep = epf->private_data;
	struct ep_look *v;
	unsigned long flags;
	unsigned int n;
	bool ready;

	poll_wait_exclusive(epf, &ep->wq, pt);
	flags = ir0_spin_lock_irqsave(&ep->lock);
	ready = ep_node_linked(&ep->rdllist);
	ir0_spin_unlock_irqrestore(&ep->lock, flags);
	if (ready)
		return 1;
	mutex_lock(&ep->mtx);
	v = ep_polled_get(ep, &n);
	mutex_unlock(&ep->mtx);
	return ep_polled_look(v, n, pt);
}

int64_t sys_epoll_wait(int epfd, struct epoll_event *events, int maxevents,
		       int timeout)
{
	struct fd ep_fd __free(fdput) = fdget(epfd);
	struct file *epf = fd_file(ep_fd);
	struct eventpoll *ep;
	uint64_t expire;
	int out;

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
	ep = epf->private_data;
	expire = (timeout < 0) ? (uint64_t)-1
			       : ktime_get_ns() + (uint64_t)timeout * NSEC_PER_MSEC;
	/* Linux ep_poll(): tell what is ready, else sleep and look again. */
	for (;;)
	{
		int ready;

		mutex_lock(&ep->mtx);
		out = ep_send_events(ep, events, maxevents);
		mutex_unlock(&ep->mtx);
		if (out != 0 || timeout == 0)
			return out;
		if (expire != (uint64_t)-1 && ktime_get_ns() >= expire)
			return 0;
		/* A signal ends the wait with EINTR, never a restart. */
		if (signal_pending(process_get_current()))
			return -EINTR;
		ready = poll_wait_until(ep_wait_ready, epf, expire);
		if (ready < 0)
			return -EINTR;
		if (ready == 0)
			return 0;
	}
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

/* The last argument of pselect6(2): a signal mask and its size. */
struct sigset_argpack
{
	const void *ss;
	size_t ss_len;
};

static int get_sigset_argpack(struct sigset_argpack *to, const void *from)
{
	struct compat_sigset_argpack compat;

	if (!in_compat_syscall())
		return copy_from_user(to, from, sizeof(*to)) != 0 ? -EFAULT : 0;
	if (copy_from_user(&compat, from, sizeof(compat)) != 0)
		return -EFAULT;
	to->ss = compat_ptr(compat.ss);
	to->ss_len = compat.ss_len;
	return 0;
}

int64_t sys_pselect6(int nfds, fd_set *readfds, fd_set *writefds,
		     fd_set *exceptfds, const struct timespec *timeout,
		     const void *sigmask)
{
	struct sigset_argpack pack;
	struct timespec ts;
	uint64_t saved_mask = 0;
	int timeout_ms = -1;
	int has_timeout = 0;
	int applied = 0;
	uint64_t start_ms = 0;
	int64_t ret;
	int rc;

	if (sigmask)
	{
		if (get_sigset_argpack(&pack, sigmask) != 0)
			return -EFAULT;
		rc = io_temp_sigmask_begin(pack.ss, pack.ss_len, &applied,
					   &saved_mask);
		if (rc < 0)
			return rc;
	}

	if (timeout)
	{
		if (get_timespec64(&ts, timeout) != 0)
		{
			io_temp_sigmask_end(applied, saved_mask, -EFAULT);
			return -EFAULT;
		}
		if (ts.tv_sec < 0 || ts.tv_nsec < 0 || ts.tv_nsec >= 1000000000L)
		{
			io_temp_sigmask_end(applied, saved_mask, -EINVAL);
			return -EINVAL;
		}
		timeout_ms = io_timeout_ms(&ts);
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
		if (put_timespec64(&ts, (void *)timeout) != 0 &&
		    ret >= 0)
			ret = -EFAULT;
	}
	io_temp_sigmask_end(applied, saved_mask, ret);
	return ret;
}
