/**
 * IR0 Kernel — Core system software
 * Copyright (C) 2026  Iván Rodriguez
 *
 * This file is part of the IR0 Operating System.
 * Distributed under the terms of the GNU General Public License v3.0.
 * See the LICENSE file in the project root for full license information.
 *
 * File: locks.c
 * Description: POSIX byte-range record locks (Linux fs/locks.c, fcntl(2)).
 */

/* SPDX-License-Identifier: GPL-3.0-only */

#include <ir0/file_lock.h>
#include <fs/vfs.h>
#include <ir0/copy_user.h>
#include <ir0/fcntl.h>
#include <ir0/kmem.h>
#include <ir0/process.h>
#include <ir0/sched.h>
#include <ir0/signals.h>
#include <ir0/spinlock.h>

#define OFFSET_MAX INT64_MAX
/* Linux fs/locks.c: how far posix_locks_deadlock() follows the chain. */
#define MAX_DEADLK_ITERATIONS 10

/*
 * One held lock: bytes [start, end] of a file, end OFFSET_MAX for "to the
 * end of the file, however it grows". The locks of one owner on one file
 * never overlap or touch with the same type: setting a lock merges them.
 */
struct file_lock
{
	struct file_lock *next;
	const void *owner;
	int32_t pid;
	short type;
	int64_t start;
	int64_t end;
};

/*
 * A file is the backend file (st_dev, st_ino), whichever name opened it.
 * flock(2) locks and record locks of one file never meet (Linux FL_FLOCK,
 * FL_POSIX), so each kind has its own context.
 */
struct lock_key
{
	uint64_t dev;
	uint64_t ino;
	int flock;
};

/* The locks of one file (Linux struct file_lock_context). */
struct file_lock_context
{
	struct file_lock_context *next;
	struct lock_key key;
	struct file_lock *locks;
};

/*
 * Nodes allocated before file_lock_lock is taken, so nothing allocates or
 * frees under it: a request needs at most one split and one new lock.
 */
struct lock_spare
{
	struct file_lock *lock[2];
	struct file_lock_context *ctx;
	struct file_lock *dead;
	struct file_lock_context *dead_ctx;
};

/*
 * An F_SETLKW caller asleep until @blocker's lock on @key goes (Linux
 * blocked_hash): woken on every change to the file's locks, it tests again.
 */
struct lock_waiter
{
	struct lock_waiter *next;
	process_t *task;
	const void *owner;
	int ofd;
	const void *blocker;
	struct lock_key key;
};

/* Guards file_lock_contexts, every lock in it and lock_waiters. */
static ir0_spinlock_t file_lock_lock = IR0_SPINLOCK_INIT(IR0_LOCK_SUBSYS);
static struct file_lock_context *file_lock_contexts;
static struct lock_waiter *lock_waiters;

static int lock_key_of(struct vfs_file *f, struct lock_key *key,
		       int64_t *size)
{
	stat_t st;
	int ret;

	ret = vfs_fstat(f, &st);
	if (ret != 0)
		return ret;
	key->dev = (uint64_t)st.st_dev;
	key->ino = (uint64_t)st.st_ino;
	key->flock = 0;
	if (size)
		*size = (int64_t)st.st_size;
	return 0;
}

static int lock_key_equal(const struct lock_key *a, const struct lock_key *b)
{
	return a->dev == b->dev && a->ino == b->ino && a->flock == b->flock;
}

static struct file_lock_context *ctx_find(const struct lock_key *key)
{
	struct file_lock_context *ctx;

	for (ctx = file_lock_contexts; ctx; ctx = ctx->next)
	{
		if (lock_key_equal(&ctx->key, key))
			return ctx;
	}
	return NULL;
}

static void ctx_unlink(struct file_lock_context *ctx, struct lock_spare *s)
{
	struct file_lock_context **pp;

	for (pp = &file_lock_contexts; *pp; pp = &(*pp)->next)
	{
		if (*pp == ctx)
		{
			*pp = ctx->next;
			ctx->next = s->dead_ctx;
			s->dead_ctx = ctx;
			return;
		}
	}
}

static int locks_overlap(const struct file_lock *a, const struct file_lock *b)
{
	return a->start <= b->end && b->start <= a->end;
}

/* @b starts right after @a ends, or the other way round, or they overlap. */
static int locks_touch(int64_t a_start, int64_t a_end, int64_t b_start,
		       int64_t b_end)
{
	return !(a_end < b_start - 1 || b_end < a_start - 1);
}

/*
 * The lock of another owner that @req cannot coexist with (Linux
 * posix_test_lock()); the lowest one when there are several.
 */
static const struct file_lock *
posix_find_conflict(const struct file_lock_context *ctx,
		    const struct file_lock *req)
{
	const struct file_lock *fl;
	const struct file_lock *found = NULL;

	if (!ctx)
		return NULL;
	for (fl = ctx->locks; fl; fl = fl->next)
	{
		if (fl->owner == req->owner || !locks_overlap(fl, req))
			continue;
		if (fl->type != F_WRLCK && req->type != F_WRLCK)
			continue;
		if (!found || fl->start < found->start)
			found = fl;
	}
	return found;
}

static struct file_lock *spare_take(struct lock_spare *s)
{
	struct file_lock *fl;
	int i;

	for (i = 0; i < 2; i++)
	{
		fl = s->lock[i];
		if (fl)
		{
			s->lock[i] = NULL;
			return fl;
		}
	}
	return NULL;
}

static void lock_kill(struct file_lock **pp, struct lock_spare *s)
{
	struct file_lock *fl = *pp;

	*pp = fl->next;
	fl->next = s->dead;
	s->dead = fl;
}

/*
 * Make @req's range of its owner's locks on @ctx exactly @req (Linux
 * posix_lock_inode()): same-type locks it touches merge into it, others
 * it overlaps are cut back or split, F_UNLCK only removes.
 */
static void posix_lock_apply(struct file_lock_context *ctx,
			     const struct file_lock *req, struct lock_spare *s)
{
	int64_t start = req->start;
	int64_t end = req->end;
	struct file_lock **pp;
	struct file_lock *fl;
	struct file_lock *n;

	if (req->type != F_UNLCK)
	{
		for (pp = &ctx->locks; (fl = *pp);)
		{
			if (fl->owner != req->owner || fl->type != req->type ||
			    !locks_touch(fl->start, fl->end, start, end))
			{
				pp = &fl->next;
				continue;
			}
			if (fl->start < start)
				start = fl->start;
			if (fl->end > end)
				end = fl->end;
			lock_kill(pp, s);
		}
	}

	for (pp = &ctx->locks; (fl = *pp);)
	{
		if (fl->owner != req->owner || fl->end < start || fl->start > end)
		{
			pp = &fl->next;
			continue;
		}
		if (fl->start < start && fl->end > end)
		{
			/* The old lock covers both sides: keep its head and tail. */
			n = spare_take(s);
			*n = *fl;
			n->start = end + 1;
			fl->end = start - 1;
			fl->next = n;
			pp = &n->next;
		}
		else if (fl->start < start)
		{
			fl->end = start - 1;
			pp = &fl->next;
		}
		else if (fl->end > end)
		{
			fl->start = end + 1;
			pp = &fl->next;
		}
		else
		{
			lock_kill(pp, s);
		}
	}

	if (req->type != F_UNLCK)
	{
		n = spare_take(s);
		*n = *req;
		n->start = start;
		n->end = end;
		n->next = ctx->locks;
		ctx->locks = n;
	}
}

static void waiter_unlink(struct lock_waiter *w)
{
	struct lock_waiter **pp;

	for (pp = &lock_waiters; *pp; pp = &(*pp)->next)
	{
		if (*pp == w)
		{
			*pp = w->next;
			return;
		}
	}
}

/*
 * Wake every task waiting for a lock on @key: the locks there changed. It
 * waits for nobody until it looks again (Linux __locks_wake_up_blocks()),
 * or posix_locks_deadlock() would see a wait that is over.
 */
static void locks_wake(const struct lock_key *key)
{
	struct lock_waiter *w;

	for (w = lock_waiters; w; w = w->next)
	{
		if (lock_key_equal(&w->key, key))
		{
			w->blocker = NULL;
			(void)wake_up_process(w->task);
		}
	}
}

/*
 * Would @caller waiting for @blocker close a cycle (Linux
 * posix_locks_deadlock())? Follow what each blocker is itself waiting for.
 */
static int posix_locks_deadlock(const void *caller, const void *blocker)
{
	const struct lock_waiter *w;
	int i;

	for (i = 0; i < MAX_DEADLK_ITERATIONS; i++)
	{
		for (w = lock_waiters; w; w = w->next)
		{
			if (!w->ofd && w->owner == blocker)
				break;
		}
		if (!w)
			return 0;
		blocker = w->blocker;
		if (blocker == caller)
			return 1;
	}
	return 0;
}

static void spare_release(struct lock_spare *s)
{
	struct file_lock *fl;
	struct file_lock_context *ctx;

	kfree(s->lock[0]);
	kfree(s->lock[1]);
	kfree(s->ctx);
	while ((fl = s->dead))
	{
		s->dead = fl->next;
		kfree(fl);
	}
	while ((ctx = s->dead_ctx))
	{
		s->dead_ctx = ctx->next;
		kfree(ctx);
	}
}

/*
 * F_SETLK of @req on the file @key: 0, -EAGAIN or -ENOLCK. With @wait
 * (F_SETLKW) a conflict sleeps until it goes instead: -EDEADLK when the
 * other owner waits for the caller, -ERESTARTSYS on a signal.
 */
static int posix_lock_file(const struct lock_key *key,
			   const struct file_lock *req, int ofd, int wait)
{
	struct lock_spare s = { 0 };
	struct lock_waiter w = { 0 };
	struct file_lock_context *ctx;
	const struct file_lock *c;
	process_t *cur = process_get_current();
	unsigned long flags;
	int queued = 0;
	int ret = 0;

	s.lock[0] = kmalloc(sizeof(struct file_lock));
	s.lock[1] = kmalloc(sizeof(struct file_lock));
	s.ctx = kmalloc(sizeof(struct file_lock_context));
	/* Removing a whole owner's range never splits: it needs no node. */
	if ((!s.lock[0] || !s.lock[1] || !s.ctx) &&
	    !(req->type == F_UNLCK && req->start == 0 && req->end == OFFSET_MAX))
	{
		spare_release(&s);
		return -ENOLCK;
	}

	if (wait && !cur)
		wait = 0;
	w.task = cur;
	w.owner = req->owner;
	w.ofd = ofd;
	w.key = *key;
	for (;;)
	{
		/*
		 * BLOCKED before the test, under the lock every waker takes:
		 * a release between the test and schedule() makes us READY.
		 */
		if (wait)
			set_current_state(PROCESS_BLOCKED);
		flags = ir0_spin_lock_irqsave(&file_lock_lock);
		ctx = ctx_find(key);
		c = req->type != F_UNLCK ? posix_find_conflict(ctx, req) : NULL;
		if (!c || !wait)
			break;
		/* Linux checks POSIX owners only: an OFD lock has no task. */
		if (!ofd && posix_locks_deadlock(req->owner, c->owner))
		{
			ret = -EDEADLK;
			goto out_unlock;
		}
		w.blocker = c->owner;
		if (!queued)
		{
			w.next = lock_waiters;
			lock_waiters = &w;
			queued = 1;
		}
		ir0_spin_unlock_irqrestore(&file_lock_lock, flags);
		/* Restarted under SA_RESTART, else EINTR (Linux F_SETLKW). */
		if (signal_pending(cur))
		{
			ret = -ERESTARTSYS;
			goto out;
		}
		if (cur->state == PROCESS_BLOCKED)
			schedule();
	}

	if (c)
	{
		ret = -EAGAIN;
	}
	else if (ctx || req->type != F_UNLCK)
	{
		if (!ctx)
		{
			ctx = s.ctx;
			s.ctx = NULL;
			ctx->key = *key;
			ctx->locks = NULL;
			ctx->next = file_lock_contexts;
			file_lock_contexts = ctx;
		}
		posix_lock_apply(ctx, req, &s);
		if (!ctx->locks)
			ctx_unlink(ctx, &s);
		locks_wake(key);
	}
out_unlock:
	ir0_spin_unlock_irqrestore(&file_lock_lock, flags);
out:
	if (wait)
		__set_current_state(PROCESS_RUNNING);
	if (queued)
	{
		flags = ir0_spin_lock_irqsave(&file_lock_lock);
		waiter_unlink(&w);
		ir0_spin_unlock_irqrestore(&file_lock_lock, flags);
	}
	spare_release(&s);
	return ret;
}

/*
 * struct flock to a byte range (Linux flock64_to_posix_lock()): l_whence
 * picks the base, a negative l_len locks the bytes before l_start, 0 runs
 * to the end of the file.
 */
static int flock_to_range(const struct vfs_file *f,
			  const struct linux_flock *l, int64_t size,
			  struct file_lock *fl)
{
	int64_t start;

	switch (l->l_whence)
	{
	case SEEK_SET:
		start = 0;
		break;
	case SEEK_CUR:
		start = f->pos;
		break;
	case SEEK_END:
		start = size;
		break;
	default:
		return -EINVAL;
	}
	if (l->l_start > OFFSET_MAX - start)
		return -EOVERFLOW;
	start += l->l_start;
	if (start < 0)
		return -EINVAL;
	if (l->l_len > 0)
	{
		if (l->l_len - 1 > OFFSET_MAX - start)
			return -EOVERFLOW;
		fl->start = start;
		fl->end = start + (l->l_len - 1);
	}
	else if (l->l_len < 0)
	{
		if (start + l->l_len < 0)
			return -EINVAL;
		fl->start = start + l->l_len;
		fl->end = start - 1;
	}
	else
	{
		fl->start = start;
		fl->end = OFFSET_MAX;
	}
	return 0;
}

/* F_GETLK (Linux fcntl_getlk()): only l_type changes when nothing conflicts. */
static int posix_test_lock(const struct lock_key *key,
			   const struct file_lock *req, struct linux_flock *l)
{
	const struct file_lock *c;
	struct file_lock found;
	unsigned long flags;
	int conflict = 0;

	flags = ir0_spin_lock_irqsave(&file_lock_lock);
	c = posix_find_conflict(ctx_find(key), req);
	if (c)
	{
		found = *c;
		conflict = 1;
	}
	ir0_spin_unlock_irqrestore(&file_lock_lock, flags);

	if (!conflict)
	{
		l->l_type = F_UNLCK;
		return 0;
	}
	l->l_type = found.type;
	l->l_whence = SEEK_SET;
	l->l_start = found.start;
	l->l_len = found.end == OFFSET_MAX ? 0 : found.end - found.start + 1;
	l->l_pid = found.pid;
	return 0;
}

int fcntl_lock(struct vfs_file *f, const void *owner, unsigned int cmd,
	       void *uarg)
{
	struct linux_flock l;
	struct file_lock req = { 0 };
	struct lock_key key;
	process_t *cur = process_get_current();
	int64_t size = 0;
	int ofd = cmd == F_OFD_GETLK || cmd == F_OFD_SETLK || cmd == F_OFD_SETLKW;
	int getlk = cmd == F_GETLK || cmd == F_OFD_GETLK;
	int wait = cmd == F_SETLKW || cmd == F_OFD_SETLKW;
	int accmode;
	int ret;

	if (!owner)
		return -EBADF;
	if (!cur)
		return -ESRCH;
	if (!ofd && !getlk && !wait && cmd != F_SETLK)
		return -EINVAL;
	if (copy_from_user(&l, uarg, sizeof(l)) != 0)
		return -EFAULT;
	if (getlk && l.l_type != F_RDLCK && l.l_type != F_WRLCK)
		return -EINVAL;
	/* Linux: an OFD request names no process, l_pid must be 0. */
	if (ofd && l.l_pid != 0)
		return -EINVAL;
	/*
	 * Only open files carry locks so far. Another descriptor (pipe,
	 * socket, device) gets the argument errors first, then ENOLCK.
	 */
	if (!f)
	{
		if (l.l_whence < SEEK_SET || l.l_whence > SEEK_END ||
		    (l.l_type != F_RDLCK && l.l_type != F_WRLCK &&
		     l.l_type != F_UNLCK))
			return -EINVAL;
		return -ENOLCK;
	}

	ret = lock_key_of(f, &key, &size);
	if (ret != 0)
		return ret;
	ret = flock_to_range(f, &l, size, &req);
	if (ret != 0)
		return ret;
	if (l.l_type != F_RDLCK && l.l_type != F_WRLCK && l.l_type != F_UNLCK)
		return -EINVAL;
	req.type = l.l_type;
	/* An OFD lock belongs to the open file description, l_pid -1. */
	req.owner = ofd ? (const void *)f : owner;
	req.pid = ofd ? -1 : cur->tgid;

	if (getlk)
	{
		ret = posix_test_lock(&key, &req, &l);
		if (ret == 0 && copy_to_user(uarg, &l, sizeof(l)) != 0)
			ret = -EFAULT;
		return ret;
	}

	/* Linux check_fmode_for_setlk(): the lock needs the matching access. */
	accmode = f->flags & IR0_O_ACCMODE;
	if (req.type == F_RDLCK && accmode == IR0_O_WRONLY)
		return -EBADF;
	if (req.type == F_WRLCK && accmode == IR0_O_RDONLY)
		return -EBADF;
	return posix_lock_file(&key, &req, ofd, wait);
}

void locks_remove_posix(struct vfs_file *f, const void *owner)
{
	struct file_lock req = { 0 };
	struct lock_key key;

	/* Most files never see a lock: skip the stat. */
	if (!f || !owner || !file_lock_contexts)
		return;
	if (lock_key_of(f, &key, NULL) != 0)
		return;
	req.owner = owner;
	req.type = F_UNLCK;
	req.start = 0;
	req.end = OFFSET_MAX;
	(void)posix_lock_file(&key, &req, 0, 0);
}

/* Does @f hold a flock(2) lock of @type on @key? */
static int flock_held(const struct lock_key *key, const struct vfs_file *f,
		      short type)
{
	struct file_lock_context *ctx;
	const struct file_lock *fl = NULL;
	unsigned long flags;

	flags = ir0_spin_lock_irqsave(&file_lock_lock);
	ctx = ctx_find(key);
	if (ctx)
	{
		for (fl = ctx->locks; fl; fl = fl->next)
		{
			if (fl->owner == f && fl->type == type)
				break;
		}
	}
	ir0_spin_unlock_irqrestore(&file_lock_lock, flags);
	return fl != NULL;
}

int flock_file(struct vfs_file *f, int operation)
{
	struct file_lock req = { .owner = f, .pid = -1, .end = OFFSET_MAX };
	struct lock_key key;
	short type;
	int ret;

	switch (operation & ~LOCK_NB)
	{
	case LOCK_SH:
		type = F_RDLCK;
		break;
	case LOCK_EX:
		type = F_WRLCK;
		break;
	case LOCK_UN:
		type = F_UNLCK;
		break;
	default:
		return -EINVAL;
	}
	ret = lock_key_of(f, &key, NULL);
	if (ret != 0)
		return ret;
	key.flock = 1;
	if (type != F_UNLCK && flock_held(&key, f, type))
		return 0;
	/*
	 * Linux flock_lock_inode(): a conversion drops the old lock first, so
	 * two files that both want the other's shared lock gone get it.
	 */
	req.type = F_UNLCK;
	ret = posix_lock_file(&key, &req, 1, 0);
	if (ret != 0 || type == F_UNLCK)
		return ret;
	req.type = type;
	return posix_lock_file(&key, &req, 1, !(operation & LOCK_NB));
}

void locks_remove_file(struct vfs_file *f)
{
	locks_remove_posix(f, f);
	if (f && file_lock_contexts)
		(void)flock_file(f, LOCK_UN);
}
