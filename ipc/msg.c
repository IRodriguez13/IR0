/* SPDX-License-Identifier: GPL-3.0-only */
/**
 * IR0 Kernel — Core system software
 * Copyright (C) 2026  Iván Rodriguez
 *
 * File: msg.c
 * Description: System V message queues: msgget, msgsnd, msgrcv and msgctl
 *              (Linux ipc/msg.c).
 */

#include <ir0/sysv_msg.h>
#include "util.h"
#include <ir0/capability.h>
#include <ir0/clock.h>
#include <ir0/compat.h>
#include <ir0/copy_user.h>
#include <ir0/errno.h>
#include <ir0/kmem.h>
#include <ir0/mutex.h>
#include <ir0/process.h>
#include <ir0/sched.h>
#include <linux/msg.h>
#include <string.h>

/* How msgrcv(2) picks a message (Linux SEARCH_*). */
enum msg_search
{
	MSG_SEARCH_ANY,
	MSG_SEARCH_EQUAL,
	MSG_SEARCH_NOTEQUAL,
	MSG_SEARCH_LESSEQUAL,
};

struct msg_msg
{
	struct msg_msg *next;
	long type;
	size_t size;
	char text[];
};

/* A task waiting for room or for a message, on its stack. */
struct msg_waiter
{
	struct msg_waiter *next;
	process_t *task;
	volatile int status;
};

struct msg_queue
{
	struct ipc_object ipc; /* first: an ipc_object is a queue */
	time_t stime;
	time_t rtime;
	time_t ctime;
	size_t cbytes;
	size_t qnum;
	size_t qbytes;
	pid_t lspid;
	pid_t lrpid;
	struct msg_msg *first;
	struct msg_msg **last;
	struct msg_waiter *receivers;
	struct msg_waiter *senders;
};

/* The queues of every namespace, their messages and their waiters. */
static DEFINE_MUTEX(msg_lock);

static struct msg_queue *msg_find(int msqid, int by_slot)
{
	return (struct msg_queue *)ipc_find(current_ipc_ids(IPC_MSG_IDS),
					    msqid, by_slot);
}

/* Each waiter tries again, or sees @result (-EIDRM). */
static void msg_wake_all(struct msg_waiter **list, int result)
{
	while (*list)
	{
		struct msg_waiter *w = *list;

		*list = w->next;
		w->status = result;
		wake_up_process(w->task);
	}
}

static void msg_wait_queue(struct msg_waiter **list, struct msg_waiter *w)
{
	w->task = process_get_current();
	w->status = IPC_SLEEPING;
	w->next = *list;
	*list = w;
}

/*
 * After ipc_sleep(), with the lock held: 1 to try again, or -errno. A
 * waiter still queued leaves its list.
 */
static int msg_wait_end(struct msg_waiter **list, struct msg_waiter *w,
			int slept)
{
	struct msg_waiter **link = list;

	if (w->status != IPC_SLEEPING)
		return w->status ? w->status : 1;
	while (*link && *link != w)
		link = &(*link)->next;
	if (*link)
		*link = w->next;
	/* Linux: a handler without SA_RESTART ends the call with EINTR. */
	return slept == -EINTR ? -ERESTARTNOHAND : 1;
}

static void msg_destroy(struct msg_queue *q)
{
	msg_wake_all(&q->receivers, -EIDRM);
	msg_wake_all(&q->senders, -EIDRM);
	while (q->first)
	{
		struct msg_msg *msg = q->first;

		q->first = msg->next;
		kfree(msg);
	}
	q->ipc.ids->units -= q->qnum;
	q->ipc.ids->bytes -= q->cbytes;
	ipc_remove(&q->ipc);
	kfree(q);
}

static int64_t msg_create(int key, int msgflg)
{
	struct msg_queue *q = kcalloc(1, sizeof(*q));
	int id;

	if (!q)
		return -ENOMEM;
	id = ipc_add(current_ipc_ids(IPC_MSG_IDS), &q->ipc, key, msgflg);
	if (id < 0)
	{
		kfree(q);
		return id;
	}
	q->qbytes = MSGMNB;
	q->ctime = clock_get_current_time();
	q->last = &q->first;
	return id;
}

static int64_t msg_get(int key, int msgflg)
{
	struct msg_queue *q;
	int ret;

	if (key == IPC_PRIVATE)
		return msg_create(key, msgflg);
	q = (struct msg_queue *)ipc_find_key(current_ipc_ids(IPC_MSG_IDS),
						    key);
	if (!q)
		return (msgflg & IPC_CREAT) ? msg_create(key, msgflg) : -ENOENT;
	if ((msgflg & IPC_CREAT) && (msgflg & IPC_EXCL))
		return -EEXIST;
	ret = ipc_permission(&q->ipc, (unsigned int)msgflg);
	return ret ? ret : q->ipc.id;
}

int64_t sys_msgget(int key, int msgflg)
{
	int64_t ret;

	mutex_lock(&msg_lock);
	ret = msg_get(key, msgflg);
	mutex_unlock(&msg_lock);
	return ret;
}

int64_t sys_msgsnd(int msqid, const void *msgp, size_t msgsz, int msgflg)
{
	struct msg_waiter w;
	struct msg_msg *msg;
	struct msg_queue *q;
	long type;
	int ret;

	if (copy_longs_from_user(&type, msgp, 1) != 0)
		return -EFAULT;
	if (msgsz > MSGMAX || msqid < 0 || type < 1)
		return -EINVAL;
	msg = kmalloc(sizeof(*msg) + msgsz);
	if (!msg)
		return -ENOMEM;
	if (copy_from_user(msg->text, (const char *)msgp + long_user_bytes(),
			   msgsz) != 0)
	{
		kfree(msg);
		return -EFAULT;
	}
	msg->type = type;
	msg->size = msgsz;
	msg->next = NULL;

	mutex_lock(&msg_lock);
	for (;;)
	{
		q = msg_find(msqid, 0);
		ret = q ? ipc_permission(&q->ipc, IPC_WANT_WRITE) : -EINVAL;
		if (ret)
			break;
		/* Linux msg_fits(): bytes, and one byte for each message. */
		if (msgsz + q->cbytes <= q->qbytes && 1 + q->qnum <= q->qbytes)
		{
			*q->last = msg;
			q->last = &msg->next;
			q->cbytes += msgsz;
			q->qnum++;
			q->ipc.ids->units++;
			q->ipc.ids->bytes += msgsz;
			q->stime = clock_get_current_time();
			q->lspid = process_get_current()->tgid;
			msg_wake_all(&q->receivers, 0);
			msg = NULL;
			break;
		}
		if (msgflg & IPC_NOWAIT)
		{
			ret = -EAGAIN;
			break;
		}
		msg_wait_queue(&q->senders, &w);
		mutex_unlock(&msg_lock);
		ret = ipc_sleep(&w.status, 0, 0);
		mutex_lock(&msg_lock);
		/* An EIDRM queue is gone: no list to leave. */
		ret = w.status == -EIDRM ? -EIDRM :
					  msg_wait_end(&q->senders, &w, ret);
		if (ret != 1)
			break;
	}
	mutex_unlock(&msg_lock);
	kfree(msg);
	return ret;
}

static int msg_matches(const struct msg_msg *msg, long type, int mode)
{
	switch (mode)
	{
	case MSG_SEARCH_ANY:
		return 1;
	case MSG_SEARCH_EQUAL:
		return msg->type == type;
	case MSG_SEARCH_NOTEQUAL:
		return msg->type != type;
	default:
		return msg->type <= type;
	}
}

/*
 * Linux find_msg(): the link to the message @type and @mode pick, the
 * lowest type for LESSEQUAL; with MSG_COPY the one at index @type.
 */
static struct msg_msg **msg_pick(struct msg_queue *q, long type, int mode,
				 int copy)
{
	struct msg_msg **link;
	struct msg_msg **best = NULL;
	long index = 0;

	for (link = &q->first; *link; link = &(*link)->next)
	{
		if (copy)
		{
			if (index++ == type)
				return link;
			continue;
		}
		if (!msg_matches(*link, type, mode))
			continue;
		if (mode != MSG_SEARCH_LESSEQUAL)
			return link;
		if (!best || (*link)->type < (*best)->type)
			best = link;
		if ((*best)->type == 1)
			break;
	}
	return best;
}

/* The message @link names leaves @q; it is the caller's. */
static struct msg_msg *msg_take(struct msg_queue *q, struct msg_msg **link)
{
	struct msg_msg *msg = *link;

	*link = msg->next;
	if (q->last == &msg->next)
		q->last = link;
	q->cbytes -= msg->size;
	q->qnum--;
	q->ipc.ids->units--;
	q->ipc.ids->bytes -= msg->size;
	q->rtime = clock_get_current_time();
	q->lrpid = process_get_current()->tgid;
	msg_wake_all(&q->senders, 0);
	return msg;
}

/* MSG_COPY: a copy of the message, which stays. */
static struct msg_msg *msg_dup(const struct msg_msg *msg)
{
	struct msg_msg *copy = kmalloc(sizeof(*copy) + msg->size);

	if (copy)
		memcpy(copy, msg, sizeof(*copy) + msg->size);
	return copy;
}

int64_t sys_msgrcv(int msqid, void *msgp, size_t msgsz, long msgtyp,
		   int msgflg)
{
	int copy = (msgflg & MSG_COPY) != 0;
	struct msg_msg *msg = NULL;
	struct msg_waiter w;
	struct msg_queue *q;
	int64_t ret;
	int mode;

	if (msqid < 0 || (long)msgsz < 0)
		return -EINVAL;
	/* Linux: MSG_COPY takes an index, never waits, and excepts nothing. */
	if (copy && ((msgflg & MSG_EXCEPT) || !(msgflg & IPC_NOWAIT)))
		return -EINVAL;
	if (msgtyp == 0 || copy)
		mode = MSG_SEARCH_ANY;
	else if (msgtyp < 0)
		mode = MSG_SEARCH_LESSEQUAL;
	else
		mode = (msgflg & MSG_EXCEPT) ? MSG_SEARCH_NOTEQUAL :
					      MSG_SEARCH_EQUAL;
	if (msgtyp < 0)
		msgtyp = msgtyp == INT64_MIN ? INT64_MAX : -msgtyp;

	mutex_lock(&msg_lock);
	for (;;)
	{
		struct msg_msg **link;

		q = msg_find(msqid, 0);
		ret = q ? ipc_permission(&q->ipc, IPC_WANT_READ) : -EINVAL;
		if (ret)
			break;
		link = msg_pick(q, msgtyp, mode, copy);
		if (link && msgsz < (*link)->size && !(msgflg & MSG_NOERROR))
		{
			ret = -E2BIG;
			break;
		}
		if (link)
		{
			msg = copy ? msg_dup(*link) : msg_take(q, link);
			ret = msg ? 0 : -ENOMEM;
			break;
		}
		if (msgflg & IPC_NOWAIT)
		{
			ret = -ENOMSG;
			break;
		}
		msg_wait_queue(&q->receivers, &w);
		mutex_unlock(&msg_lock);
		ret = ipc_sleep(&w.status, 0, 0);
		mutex_lock(&msg_lock);
		ret = w.status == -EIDRM ? -EIDRM :
					  msg_wait_end(&q->receivers, &w, (int)ret);
		if (ret != 1)
			break;
	}
	mutex_unlock(&msg_lock);
	if (!msg)
		return ret;
	/* Linux: a fault here loses the message. */
	if (msgsz > msg->size)
		msgsz = msg->size;
	ret = copy_longs_to_user(msgp, &msg->type, 1) ||
		      copy_to_user((char *)msgp + long_user_bytes(), msg->text,
				   msgsz) ? -EFAULT : (int64_t)msgsz;
	kfree(msg);
	return ret;
}

static int msg_info(int cmd, void *buf)
{
	struct msginfo info = {
		.msgpool = MSGPOOL,
		.msgmap = MSGMAP,
		.msgmax = MSGMAX,
		.msgmnb = MSGMNB,
		.msgmni = MSGMNI,
		.msgssz = MSGSSZ,
		.msgtql = MSGTQL,
		.msgseg = MSGSEG,
	};
	const struct ipc_object *obj;
	const struct ipc_ids *ids;
	int last;

	mutex_lock(&msg_lock);
	ids = current_ipc_ids(IPC_MSG_IDS);
	if (cmd == MSG_INFO)
	{
		/* Linux: the queues, the messages and their bytes in use. */
		info.msgpool = 0;
		for (obj = ids->objects; obj; obj = obj->next)
			info.msgpool++;
		info.msgmap = (int)ids->units;
		info.msgtql = (int)ids->bytes;
	}
	last = ipc_last_slot(ids);
	mutex_unlock(&msg_lock);
	return copy_to_user(buf, &info, sizeof(info)) ? -EFAULT : last;
}

static int msg_stat(int msqid, int cmd, void *buf)
{
	struct msqid64_ds ds;
	struct msg_queue *q;
	int ret = -EINVAL;

	memset(&ds, 0, sizeof(ds));
	mutex_lock(&msg_lock);
	q = msg_find(msqid, cmd != IPC_STAT);
	if (q)
		ret = cmd == MSG_STAT_ANY ? 0 :
			ipc_permission(&q->ipc, IPC_WANT_READ);
	if (ret == 0)
	{
		ds.msg_perm = ipc_perm_user(&q->ipc);
		ds.msg_stime = q->stime;
		ds.msg_rtime = q->rtime;
		ds.msg_ctime = q->ctime;
		ds.msg_cbytes = q->cbytes;
		ds.msg_qnum = q->qnum;
		ds.msg_qbytes = q->qbytes;
		ds.msg_lspid = q->lspid;
		ds.msg_lrpid = q->lrpid;
		ret = cmd == IPC_STAT ? 0 : q->ipc.id;
	}
	mutex_unlock(&msg_lock);
	if (ret >= 0 && copy_msqid_to_user(buf, &ds) != 0)
		return -EFAULT;
	return ret;
}

static int msg_change(int msqid, int cmd, const void *buf)
{
	struct msqid64_ds ds;
	struct msg_queue *q;
	int ret = -EINVAL;

	if (cmd == IPC_SET && copy_msqid_from_user(&ds, buf) != 0)
		return -EFAULT;
	mutex_lock(&msg_lock);
	q = msg_find(msqid, 0);
	if (q)
		ret = ipc_owner(&q->ipc);
	if (ret == 0 && cmd == IPC_SET)
	{
		if (ds.msg_qbytes > MSGMNB && !capable(CAP_SYS_RESOURCE))
		{
			ret = -EPERM;
		}
		else
		{
			ret = ipc_set_perm(&q->ipc, &ds.msg_perm);
		}
		if (ret == 0)
		{
			q->qbytes = ds.msg_qbytes;
			q->ctime = clock_get_current_time();
			/* Room may have changed: the senders look again. */
			msg_wake_all(&q->senders, 0);
		}
	}
	else if (ret == 0)
	{
		msg_destroy(q);
	}
	mutex_unlock(&msg_lock);
	return ret;
}

int64_t sys_msgctl(int msqid, int cmd, void *buf)
{
	if (msqid < 0 || cmd < 0)
		return -EINVAL;
	switch (cmd)
	{
	case IPC_INFO:
	case MSG_INFO:
		return msg_info(cmd, buf);
	case IPC_STAT:
	case MSG_STAT:
	case MSG_STAT_ANY:
		return msg_stat(msqid, cmd, buf);
	case IPC_SET:
	case IPC_RMID:
		return msg_change(msqid, cmd, buf);
	default:
		return -EINVAL;
	}
}

void msg_exit_ns(struct ipc_namespace *ns)
{
	mutex_lock(&msg_lock);
	while (ns->ids[IPC_MSG_IDS].objects)
		msg_destroy((struct msg_queue *)ns->ids[IPC_MSG_IDS].objects);
	mutex_unlock(&msg_lock);
}
