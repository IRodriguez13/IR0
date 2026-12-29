/* SPDX-License-Identifier: GPL-3.0-only */
/**
 * IR0 Kernel — Core system software
 * Copyright (C) 2026  Iván Rodriguez
 *
 * File: sem.c
 * Description: System V semaphores: semget, semop, semtimedop and semctl,
 *              with SEM_UNDO (Linux ipc/sem.c).
 */

#include <ir0/sysv_sem.h>
#include "util.h"
#include <ir0/clock.h>
#include <ir0/clock_wait.h>
#include <ir0/clone.h>
#include <ir0/copy_user.h>
#include <ir0/time_user.h>
#include <ir0/errno.h>
#include <ir0/kmem.h>
#include <ir0/mutex.h>
#include <ir0/process.h>
#include <ir0/sched.h>
#include <ir0/time.h>
#include <linux/sem.h>
#include <string.h>

/* The operations of one semop(2) that fit on the stack. */
#define SEM_FAST_OPS	16

struct sem_value
{
	int val;
	pid_t pid; /* the last to change it */
};

struct sem_set;

/*
 * The adjustments of one undo list for one set (Linux struct sem_undo):
 * on the list of the tasks that share it, and on the list of the set.
 */
struct sem_adj
{
	struct sem_adj *next_in_list;
	struct sem_adj *next_in_set;
	struct sem_set *set; /* NULL once the set is removed */
	short adj[];
};

/* The undo record of the tasks of one CLONE_SYSVSEM group. */
struct sem_undo_list
{
	int refs;
	struct sem_adj *adjs;
};

/* One semop(2) that waits (Linux struct sem_queue), on its stack. */
struct sem_waiter
{
	struct sem_waiter *next;
	process_t *task;
	const struct sembuf *sops;
	int nsops;
	int blocking; /* the operation that waits */
	struct sem_adj *adj;
	pid_t pid;
	volatile int status;
};

struct sem_set
{
	struct ipc_object ipc; /* first: an ipc_object is a set */
	time_t otime;
	time_t ctime;
	int nsems;
	struct sem_waiter *waiting; /* in arrival order */
	struct sem_adj *adjs;
	struct sem_value sems[];
};

/* The sets of every namespace, their waiters and every undo list. */
static DEFINE_MUTEX(sem_lock);

static struct sem_set *sem_find(int semid, int by_slot)
{
	return (struct sem_set *)ipc_find(current_ipc_ids(IPC_SEM_IDS),
					  semid, by_slot);
}

static pid_t sem_tgid(void)
{
	return process_get_current()->tgid;
}

static int sem_alters(const struct sembuf *sops, int nsops)
{
	int i;

	for (i = 0; i < nsops; i++)
	{
		if (sops[i].sem_op)
			return 1;
	}
	return 0;
}

/*
 * Linux perform_atomic_semop(): all of @sops or none. Returns 0 when they
 * ran, 1 when one must wait (its index in *@blocking), or -errno.
 */
static int sem_try(struct sem_set *set, const struct sembuf *sops, int nsops,
		   struct sem_adj *adj, pid_t pid, int *blocking)
{
	int ret = 1;
	int i;

	for (i = 0; i < nsops; i++)
	{
		const struct sembuf *sop = &sops[i];
		struct sem_value *sem = &set->sems[sop->sem_num];
		int result = sem->val + sop->sem_op;

		if ((!sop->sem_op && sem->val) || result < 0)
		{
			*blocking = i;
			ret = (sop->sem_flg & IPC_NOWAIT) ? -EAGAIN : 1;
			goto undo;
		}
		if (result > SEMVMX)
		{
			ret = -ERANGE;
			goto undo;
		}
		if (sop->sem_flg & SEM_UNDO)
		{
			int undo = adj->adj[sop->sem_num] - sop->sem_op;

			if (undo < -SEMAEM - 1 || undo > SEMAEM)
			{
				ret = -ERANGE;
				goto undo;
			}
			adj->adj[sop->sem_num] = (short)undo;
		}
		sem->val = result;
	}
	for (i = 0; i < nsops; i++)
		set->sems[sops[i].sem_num].pid = pid;
	return 0;

undo:
	while (--i >= 0)
	{
		set->sems[sops[i].sem_num].val -= sops[i].sem_op;
		if (sops[i].sem_flg & SEM_UNDO)
			adj->adj[sops[i].sem_num] += sops[i].sem_op;
	}
	return ret;
}

/* The waiter, whose stack holds @w, leaves only after it takes the lock. */
static void sem_waiter_done(struct sem_waiter *w, int result)
{
	w->status = result;
	wake_up_process(w->task);
}

/*
 * Linux update_queue(): the waiters that can run now, in arrival order.
 * One that changed a value may let an earlier one run: start again.
 */
static void sem_update(struct sem_set *set)
{
	struct sem_waiter **link = &set->waiting;

	while (*link)
	{
		struct sem_waiter *w = *link;
		int ret = sem_try(set, w->sops, w->nsops, w->adj, w->pid,
				  &w->blocking);

		if (ret == 1)
		{
			link = &w->next;
			continue;
		}
		*link = w->next;
		if (ret == 0)
			set->otime = clock_get_current_time();
		sem_waiter_done(w, ret);
		if (ret == 0 && sem_alters(w->sops, w->nsops))
			link = &set->waiting;
	}
}

static void sem_unlink_waiter(struct sem_set *set, struct sem_waiter *w)
{
	struct sem_waiter **link = &set->waiting;

	while (*link && *link != w)
		link = &(*link)->next;
	if (*link)
		*link = w->next;
}

static void sem_unlink_adj(struct sem_set *set, struct sem_adj *adj)
{
	struct sem_adj **link = &set->adjs;

	while (*link != adj)
		link = &(*link)->next_in_set;
	*link = adj->next_in_set;
}

/* Linux freeary(): the waiters get EIDRM, the undo records lose the set. */
static void sem_destroy(struct sem_set *set)
{
	struct sem_adj *adj;

	while (set->waiting)
	{
		struct sem_waiter *w = set->waiting;

		set->waiting = w->next;
		sem_waiter_done(w, -EIDRM);
	}
	for (adj = set->adjs; adj; adj = adj->next_in_set)
		adj->set = NULL;
	set->ipc.ids->units -= (size_t)set->nsems;
	ipc_remove(&set->ipc);
	kfree(set);
}

/*
 * The adjustments of the caller's undo list for @set, made if missing
 * (Linux find_alloc_undo()). Records of removed sets go on the way.
 */
static struct sem_adj *sem_adj_get(struct sem_set *set)
{
	process_t *task = process_get_current();
	struct sem_undo_list *list = task->sysvsem;
	struct sem_adj **link;
	struct sem_adj *adj;

	if (!list)
	{
		list = kcalloc(1, sizeof(*list));
		if (!list)
			return NULL;
		list->refs = 1;
		task->sysvsem = list;
	}
	link = &list->adjs;
	while ((adj = *link) != NULL)
	{
		if (adj->set == set)
			return adj;
		if (!adj->set)
		{
			*link = adj->next_in_list;
			kfree(adj);
			continue;
		}
		link = &adj->next_in_list;
	}
	adj = kcalloc(1, sizeof(*adj) + (size_t)set->nsems * sizeof(short));
	if (!adj)
		return NULL;
	adj->set = set;
	adj->next_in_list = list->adjs;
	list->adjs = adj;
	adj->next_in_set = set->adjs;
	set->adjs = adj;
	return adj;
}

static int64_t sem_create(int key, int nsems, int semflg)
{
	struct ipc_ids *ids = current_ipc_ids(IPC_SEM_IDS);
	struct sem_set *set;
	int id;

	if (nsems <= 0 || nsems > SEMMSL)
		return -EINVAL;
	if (ids->units + (size_t)nsems > SEMMNS)
		return -ENOSPC;
	set = kcalloc(1, sizeof(*set) + (size_t)nsems * sizeof(set->sems[0]));
	if (!set)
		return -ENOMEM;
	id = ipc_add(ids, &set->ipc, key, semflg);
	if (id < 0)
	{
		kfree(set);
		return id;
	}
	set->nsems = nsems;
	set->ctime = clock_get_current_time();
	ids->units += (size_t)nsems;
	return id;
}

static int64_t sem_get(int key, int nsems, int semflg)
{
	struct sem_set *set;
	int ret;

	if (nsems < 0 || nsems > SEMMSL)
		return -EINVAL;
	if (key == IPC_PRIVATE)
		return sem_create(key, nsems, semflg);
	set = (struct sem_set *)ipc_find_key(current_ipc_ids(IPC_SEM_IDS),
						  key);
	if (!set)
		return (semflg & IPC_CREAT) ? sem_create(key, nsems, semflg) :
					      -ENOENT;
	if ((semflg & IPC_CREAT) && (semflg & IPC_EXCL))
		return -EEXIST;
	ret = ipc_permission(&set->ipc, (unsigned int)semflg);
	if (ret)
		return ret;
	if (nsems > set->nsems)
		return -EINVAL;
	return set->ipc.id;
}

int64_t sys_semget(int key, int nsems, int semflg)
{
	int64_t ret;

	mutex_lock(&sem_lock);
	ret = sem_get(key, nsems, semflg);
	mutex_unlock(&sem_lock);
	return ret;
}

/* The operations, under the lock: 0, 1 to wait in @w, or -errno. */
static int sem_op_locked(int semid, const struct sembuf *sops, int nsops,
			 struct sem_waiter *w, struct sem_set **out)
{
	int undo = 0;
	int max = 0;
	struct sem_set *set;
	int ret;
	int i;

	for (i = 0; i < nsops; i++)
	{
		if (sops[i].sem_num >= max)
			max = sops[i].sem_num;
		if (sops[i].sem_flg & SEM_UNDO)
			undo = 1;
	}
	set = sem_find(semid, 0);
	if (!set)
		return -EINVAL;
	if (max >= set->nsems)
		return -EFBIG;
	ret = ipc_permission(&set->ipc, sem_alters(sops, nsops) ?
						IPC_WANT_WRITE : IPC_WANT_READ);
	if (ret)
		return ret;
	w->adj = NULL;
	if (undo)
	{
		w->adj = sem_adj_get(set);
		if (!w->adj)
			return -ENOMEM;
	}
	w->pid = sem_tgid();
	ret = sem_try(set, sops, nsops, w->adj, w->pid, &w->blocking);
	if (ret == 0)
	{
		set->otime = clock_get_current_time();
		if (sem_alters(sops, nsops))
			sem_update(set);
	}
	else if (ret == 1)
	{
		struct sem_waiter **link = &set->waiting;

		while (*link)
			link = &(*link)->next;
		w->next = NULL;
		*link = w;
		*out = set;
	}
	return ret;
}

int64_t sys_semtimedop(int semid, struct sembuf *usops, size_t nsops,
		       const struct timespec *utimeout)
{
	struct sembuf fast[SEM_FAST_OPS];
	struct sembuf *sops = fast;
	struct sem_waiter w;
	struct sem_set *set = NULL;
	uint64_t deadline = 0;
	int ret;

	if (semid < 0 || nsops < 1)
		return -EINVAL;
	if (nsops > SEMOPM)
		return -E2BIG;
	if (nsops > SEM_FAST_OPS)
	{
		sops = kmalloc(nsops * sizeof(*sops));
		if (!sops)
			return -ENOMEM;
	}
	ret = copy_from_user(sops, usops, nsops * sizeof(*sops)) ? -EFAULT : 0;
	if (ret == 0 && utimeout)
	{
		struct timespec ts;

		ret = get_timespec64(&ts, utimeout) ? -EFAULT :
			ir0_clock_deadline_ns(&ts, 0, 0, &deadline);
	}
	if (ret)
		goto out;

	w.task = process_get_current();
	w.sops = sops;
	w.nsops = (int)nsops;
	w.status = IPC_SLEEPING;
	mutex_lock(&sem_lock);
	ret = sem_op_locked(semid, sops, (int)nsops, &w, &set);
	mutex_unlock(&sem_lock);
	if (ret != 1)
		goto out;

	ret = ipc_sleep(&w.status, utimeout != NULL, deadline);
	mutex_lock(&sem_lock);
	if (w.status != IPC_SLEEPING)
		ret = w.status;
	else
		sem_unlink_waiter(set, &w);
	mutex_unlock(&sem_lock);
out:
	if (sops != fast)
		kfree(sops);
	return ret;
}

int64_t sys_semop(int semid, struct sembuf *sops, size_t nsops)
{
	return sys_semtimedop(semid, sops, nsops, NULL);
}

/* Linux count_semcnt(): the waiters whose blocking operation is on @num. */
static int sem_count_waiters(const struct sem_set *set, int num, int zero)
{
	const struct sem_waiter *w;
	int count = 0;

	for (w = set->waiting; w; w = w->next)
	{
		const struct sembuf *sop = &w->sops[w->blocking];

		if (sop->sem_num == num && (zero ? sop->sem_op == 0 :
						   sop->sem_op < 0))
			count++;
	}
	return count;
}

static int sem_info(int cmd, void *buf)
{
	struct seminfo info = {
		.semmni = SEMMNI,
		.semmns = SEMMNS,
		.semmsl = SEMMSL,
		.semopm = SEMOPM,
		.semvmx = SEMVMX,
		.semmnu = SEMMNU,
		.semmap = SEMMAP,
		.semume = SEMUME,
		.semusz = SEMUSZ,
		.semaem = SEMAEM,
	};
	const struct ipc_object *obj;
	const struct ipc_ids *ids;
	int last;

	mutex_lock(&sem_lock);
	ids = current_ipc_ids(IPC_SEM_IDS);
	if (cmd == SEM_INFO)
	{
		/* Linux: the sets and the semaphores in use. */
		info.semusz = 0;
		for (obj = ids->objects; obj; obj = obj->next)
			info.semusz++;
		info.semaem = (int)ids->units;
	}
	last = ipc_last_slot(ids);
	mutex_unlock(&sem_lock);
	return copy_to_user(buf, &info, sizeof(info)) ? -EFAULT : last;
}

static int sem_stat(int semid, int cmd, void *buf)
{
	struct semid64_ds ds;
	struct sem_set *set;
	int ret = -EINVAL;

	memset(&ds, 0, sizeof(ds));
	mutex_lock(&sem_lock);
	set = sem_find(semid, cmd != IPC_STAT);
	if (set)
		ret = cmd == SEM_STAT_ANY ? 0 :
			ipc_permission(&set->ipc, IPC_WANT_READ);
	if (ret == 0)
	{
		ds.sem_perm = ipc_perm_user(&set->ipc);
		ds.sem_otime = set->otime;
		ds.sem_ctime = set->ctime;
		ds.sem_nsems = (unsigned long)set->nsems;
		ret = cmd == IPC_STAT ? 0 : set->ipc.id;
	}
	mutex_unlock(&sem_lock);
	if (ret >= 0 && copy_to_user(buf, &ds, sizeof(ds)) != 0)
		return -EFAULT;
	return ret;
}

static int sem_change(int semid, int cmd, const void *buf)
{
	struct semid64_ds ds;
	struct sem_set *set;
	int ret = -EINVAL;

	if (cmd == IPC_SET && copy_from_user(&ds, buf, sizeof(ds)) != 0)
		return -EFAULT;
	mutex_lock(&sem_lock);
	set = sem_find(semid, 0);
	if (set)
		ret = ipc_owner(&set->ipc);
	if (ret == 0 && cmd == IPC_SET)
	{
		ret = ipc_set_perm(&set->ipc, &ds.sem_perm);
		if (ret == 0)
			set->ctime = clock_get_current_time();
	}
	else if (ret == 0)
	{
		sem_destroy(set);
	}
	mutex_unlock(&sem_lock);
	return ret;
}

/* SETVAL and SETALL: no undo record keeps an adjustment of @num (-1: all). */
static void sem_set_values(struct sem_set *set, int num,
			   const unsigned short *vals, int val)
{
	struct sem_adj *adj;
	pid_t pid = sem_tgid();
	int i;

	for (i = 0; i < set->nsems; i++)
	{
		if (num >= 0 && i != num)
			continue;
		set->sems[i].val = num >= 0 ? val : vals[i];
		set->sems[i].pid = pid;
		for (adj = set->adjs; adj; adj = adj->next_in_set)
			adj->adj[i] = 0;
	}
	set->ctime = clock_get_current_time();
	sem_update(set);
}

/* The set @semid, if the caller may access it as @want asks. */
static int sem_lookup(int semid, unsigned int want, struct sem_set **out)
{
	struct sem_set *set = sem_find(semid, 0);

	if (!set)
		return -EINVAL;
	*out = set;
	return ipc_permission(&set->ipc, want);
}

static int sem_getall(int semid, unsigned short *uvals)
{
	unsigned short *vals = NULL;
	struct sem_set *set;
	int nsems = 0;
	int ret;
	int i;

	for (;;)
	{
		mutex_lock(&sem_lock);
		ret = sem_lookup(semid, IPC_WANT_READ, &set);
		if (ret == 0 && vals && set->nsems == nsems)
		{
			for (i = 0; i < nsems; i++)
				vals[i] = (unsigned short)set->sems[i].val;
			break;
		}
		if (ret == 0)
			nsems = set->nsems;
		mutex_unlock(&sem_lock);
		kfree(vals);
		vals = NULL;
		if (ret)
			return ret;
		vals = kmalloc((size_t)nsems * sizeof(*vals));
		if (!vals)
			return -ENOMEM;
	}
	mutex_unlock(&sem_lock);
	ret = copy_to_user(uvals, vals, (size_t)nsems * sizeof(*vals)) ?
		      -EFAULT : 0;
	kfree(vals);
	return ret;
}

static int sem_setall(int semid, const unsigned short *uvals)
{
	unsigned short *vals = NULL;
	struct sem_set *set;
	int nsems;
	int ret;
	int i;

	mutex_lock(&sem_lock);
	ret = sem_lookup(semid, IPC_WANT_WRITE, &set);
	nsems = ret == 0 ? set->nsems : 0;
	mutex_unlock(&sem_lock);
	if (ret)
		return ret;
	vals = kmalloc((size_t)nsems * sizeof(*vals));
	if (!vals)
		return -ENOMEM;
	ret = copy_from_user(vals, uvals, (size_t)nsems * sizeof(*vals)) ?
		      -EFAULT : 0;
	for (i = 0; ret == 0 && i < nsems; i++)
	{
		if (vals[i] > SEMVMX)
			ret = -ERANGE;
	}
	if (ret == 0)
	{
		mutex_lock(&sem_lock);
		ret = sem_lookup(semid, IPC_WANT_WRITE, &set);
		/* Removed and made again with another size in between. */
		if (ret == 0 && set->nsems != nsems)
			ret = -EIDRM;
		if (ret == 0)
			sem_set_values(set, -1, vals, 0);
		mutex_unlock(&sem_lock);
	}
	kfree(vals);
	return ret;
}

/* GETVAL, GETPID, GETNCNT, GETZCNT and SETVAL of semaphore @num. */
static int sem_one(int semid, int num, int cmd, int val)
{
	struct sem_set *set;
	int ret;

	if (cmd == SETVAL && (val < 0 || val > SEMVMX))
		return -ERANGE;
	mutex_lock(&sem_lock);
	ret = sem_lookup(semid, cmd == SETVAL ? IPC_WANT_WRITE : IPC_WANT_READ,
			 &set);
	if (ret == 0 && (num < 0 || num >= set->nsems))
		ret = -EINVAL;
	if (ret == 0)
	{
		switch (cmd)
		{
		case GETVAL:
			ret = set->sems[num].val;
			break;
		case GETPID:
			ret = set->sems[num].pid;
			break;
		case GETNCNT:
			ret = sem_count_waiters(set, num, 0);
			break;
		case GETZCNT:
			ret = sem_count_waiters(set, num, 1);
			break;
		default:
			sem_set_values(set, num, NULL, val);
			break;
		}
	}
	mutex_unlock(&sem_lock);
	return ret;
}

int64_t sys_semctl(int semid, int semnum, int cmd, unsigned long arg)
{
	void *buf = (void *)arg;

	if (semid < 0)
		return -EINVAL;
	switch (cmd)
	{
	case IPC_INFO:
	case SEM_INFO:
		return sem_info(cmd, buf);
	case IPC_STAT:
	case SEM_STAT:
	case SEM_STAT_ANY:
		return sem_stat(semid, cmd, buf);
	case IPC_SET:
	case IPC_RMID:
		return sem_change(semid, cmd, buf);
	case GETALL:
		return sem_getall(semid, buf);
	case SETALL:
		return sem_setall(semid, buf);
	case GETVAL:
	case GETPID:
	case GETNCNT:
	case GETZCNT:
	case SETVAL:
		/* union semun by value: val is its low 32 bits. */
		return sem_one(semid, semnum, cmd, (int)arg);
	default:
		return -EINVAL;
	}
}

int copy_semundo(process_t *child, process_t *parent, unsigned long flags)
{
	struct sem_undo_list *list;

	child->sysvsem = NULL;
	if (!(flags & CLONE_SYSVSEM))
		return 0;
	mutex_lock(&sem_lock);
	list = parent->sysvsem;
	if (!list)
	{
		list = kcalloc(1, sizeof(*list));
		if (list)
		{
			list->refs = 1;
			parent->sysvsem = list;
		}
	}
	if (list)
	{
		list->refs++;
		child->sysvsem = list;
	}
	mutex_unlock(&sem_lock);
	return list ? 0 : -ENOMEM;
}

/* Linux exit_sem(): the last task of the list applies its adjustments. */
void exit_sem(process_t *task)
{
	struct sem_undo_list *list = task->sysvsem;
	struct sem_adj *adj;

	if (!list)
		return;
	mutex_lock(&sem_lock);
	task->sysvsem = NULL;
	if (--list->refs > 0)
	{
		mutex_unlock(&sem_lock);
		return;
	}
	while ((adj = list->adjs) != NULL)
	{
		struct sem_set *set = adj->set;
		int i;

		list->adjs = adj->next_in_list;
		if (set)
		{
			for (i = 0; i < set->nsems; i++)
			{
				int val;

				if (!adj->adj[i])
					continue;
				/* Linux: clamped, never an error at exit. */
				val = set->sems[i].val + adj->adj[i];
				set->sems[i].val = val < 0 ? 0 :
						   val > SEMVMX ? SEMVMX : val;
				set->sems[i].pid = task->tgid;
			}
			sem_unlink_adj(set, adj);
			sem_update(set);
		}
		kfree(adj);
	}
	mutex_unlock(&sem_lock);
	kfree(list);
}

void sem_exit_ns(struct ipc_namespace *ns)
{
	mutex_lock(&sem_lock);
	while (ns->ids[IPC_SEM_IDS].objects)
		sem_destroy((struct sem_set *)ns->ids[IPC_SEM_IDS].objects);
	mutex_unlock(&sem_lock);
}
