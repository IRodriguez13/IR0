/* SPDX-License-Identifier: GPL-3.0-only */
/**
 * IR0 Kernel — Core system software
 * Copyright (C) 2026  Iván Rodriguez
 *
 * File: mqueue.c
 * Description: POSIX message queues (Linux ipc/mqueue.c): mq_open(3) and
 *              friends on the queues of the caller's IPC namespace, each
 *              open queue a file of its own, and the /proc/sys/fs/mqueue
 *              limits. The mqueue filesystem shows them (mqueue_fs.c).
 */

#include <ir0/mqueue.h>
#include "mqueue.h"
#include "util.h"
#include <ir0/capability.h>
#include <ir0/clock.h>
#include <ir0/clock_wait.h>
#include <ir0/copy_user.h>
#include <ir0/cred.h>
#include <ir0/errno.h>
#include <ir0/fcntl.h>
#include <ir0/file.h>
#include <ir0/kmem.h>
#include <ir0/open_flags.h>
#include <ir0/pid_namespace.h>
#include <ir0/poll.h>
#include <ir0/process.h>
#include <ir0/sched.h>
#include <ir0/signals.h>
#include <ir0/spinlock.h>
#include <ir0/time.h>
#include <ir0/timekeeping.h>
#include <ir0/user_namespace.h>
#include <ir0/wait.h>
#include <string.h>

/* Linux include/linux/mqueue.h and ipc/mq_sysctl.c. */
#define MQ_PRIO_MAX 32768U
#define MQ_NAME_MAX 255
#define HARD_MSGMAX 65536UL
#define HARD_MSGSIZEMAX (16UL * 1024 * 1024)
#define MIN_MSGMAX 1UL
#define MIN_MSGSIZEMAX 128UL
/* What the size of a queue file is (Linux FILENT_SIZE). */
#define MQ_FILENT_SIZE 80
/* struct sigevent: sigev_notify (Linux SIGEV_*). */
#define MQ_SIGEV_SIGNAL 0
#define MQ_SIGEV_NONE 1
#define MQ_SIGEV_THREAD 2

/* include/uapi/linux/mqueue.h */
struct mq_attr
{
	long mq_flags;
	long mq_maxmsg;
	long mq_msgsize;
	long mq_curmsgs;
	long reserved[4];
};

/* Linux struct sigevent: 64 bytes, the notification first. */
struct mq_sigevent
{
	uint64_t value;
	int32_t signo;
	int32_t notify;
	char pad[64 - 16];
};

struct mq_msg
{
	struct mq_msg *next;
	unsigned int prio;
	size_t len;
	char data[];
};

/*
 * One queue (Linux struct mqueue_inode_info). Its name and each open
 * description of it hold a reference; a description also holds its
 * namespace, so @ns outlives the queue.
 */
struct mqueue
{
	refcount_t count;
	struct mqueue *next; /* in @ns, while it has a name */
	struct ipc_namespace *ns;
	char *name;
	mode_t mode;
	uid_t uid;
	gid_t gid;
	time_t atime;
	time_t mtime;
	time_t ctime;
	long maxmsg;
	long msgsize;
	long curmsgs;
	size_t qsize; /* the bytes of its messages, QSIZE */
	struct mq_msg *msgs; /* highest priority first, FIFO within one */
	unsigned int receivers; /* blocked in mq_timedreceive(3) */
	wait_queue_head_t wait;
	/* mq_notify(3): the process told, referenced, and how. */
	process_t *notify_owner;
	int notify_kind;
	int notify_signo;
	uint64_t notify_value;
};

/* Every namespace's queue list, and the state of every queue. */
static ir0_spinlock_t mq_lock = IR0_SPINLOCK_INIT(IR0_LOCK_SUBSYS);

static const unsigned long mq_limits_init[MQ_SYSCTLS] = MQ_LIMITS_INIT;

/* The Linux range of each limit (ipc/mq_sysctl.c). */
static const unsigned long mq_limit_min[MQ_SYSCTLS] = {
	[MQ_QUEUES_MAX] = 0,
	[MQ_MSG_MAX] = MIN_MSGMAX,
	[MQ_MSGSIZE_MAX] = MIN_MSGSIZEMAX,
	[MQ_MSG_DEFAULT] = MIN_MSGMAX,
	[MQ_MSGSIZE_DEFAULT] = MIN_MSGSIZEMAX,
};

static const unsigned long mq_limit_max[MQ_SYSCTLS] = {
	[MQ_QUEUES_MAX] = INT32_MAX,
	[MQ_MSG_MAX] = HARD_MSGMAX,
	[MQ_MSGSIZE_MAX] = HARD_MSGSIZEMAX,
	[MQ_MSG_DEFAULT] = HARD_MSGMAX,
	[MQ_MSGSIZE_DEFAULT] = HARD_MSGSIZEMAX,
};

static const struct file_operations mq_fops;

void mq_init_ns(struct ipc_namespace *ns)
{
	memcpy(ns->mq.limits, mq_limits_init, sizeof(ns->mq.limits));
	ns->mq.queues = NULL;
	ns->mq.queues_count = 0;
}

unsigned long mq_sysctl_get(enum mq_sysctl which)
{
	return current_ipc_ns()->mq.limits[which];
}

int mq_sysctl_set(enum mq_sysctl which, unsigned long value)
{
	unsigned long flags;

	if (value < mq_limit_min[which] || value > mq_limit_max[which])
		return -EINVAL;
	flags = ir0_spin_lock_irqsave(&mq_lock);
	current_ipc_ns()->mq.limits[which] = value;
	ir0_spin_unlock_irqrestore(&mq_lock, flags);
	return 0;
}

static void mq_put_owner(process_t *owner)
{
	if (owner)
		put_task_struct(owner);
}

/* The last reference: the queue and its messages go. */
static void mq_put(struct mqueue *q)
{
	struct mq_msg *m;
	unsigned long flags;

	if (!refcount_dec_and_test(&q->count))
		return;
	flags = ir0_spin_lock_irqsave(&mq_lock);
	q->ns->mq.queues_count--;
	ir0_spin_unlock_irqrestore(&mq_lock, flags);
	while ((m = q->msgs))
	{
		q->msgs = m->next;
		kfree(m);
	}
	mq_put_owner(q->notify_owner);
	kfree(q->name);
	kfree(q);
}

/* The queue @name of @ns. mq_lock held. */
static struct mqueue *mq_find(struct ipc_namespace *ns, const char *name)
{
	struct mqueue *q;

	for (q = ns->mq.queues; q; q = q->next)
		if (strcmp(q->name, name) == 0)
			return q;
	return NULL;
}

/* Take @q out of its namespace's names. mq_lock held. */
static void mq_unname(struct mqueue *q)
{
	struct mqueue **link = &q->ns->mq.queues;

	while (*link && *link != q)
		link = &(*link)->next;
	if (*link)
		*link = q->next;
	q->next = NULL;
}

void mq_exit_ns(struct ipc_namespace *ns)
{
	struct mqueue *q;
	unsigned long flags;

	for (;;)
	{
		flags = ir0_spin_lock_irqsave(&mq_lock);
		q = ns->mq.queues;
		if (q)
			mq_unname(q);
		ir0_spin_unlock_irqrestore(&mq_lock, flags);
		if (!q)
			return;
		mq_put(q);
	}
}

/*
 * Linux mq_attr_ok(): the limits a new queue asks for, within the
 * namespace's unless the caller has CAP_SYS_RESOURCE.
 */
static int mq_attr_ok(const struct ipc_namespace *ns, const struct mq_attr *a)
{
	if (a->mq_maxmsg <= 0 || a->mq_msgsize <= 0)
		return -EINVAL;
	if (capable(CAP_SYS_RESOURCE))
	{
		if ((unsigned long)a->mq_maxmsg > HARD_MSGMAX ||
		    (unsigned long)a->mq_msgsize > HARD_MSGSIZEMAX)
			return -EINVAL;
	}
	else if ((unsigned long)a->mq_maxmsg > ns->mq.limits[MQ_MSG_MAX] ||
		 (unsigned long)a->mq_msgsize > ns->mq.limits[MQ_MSGSIZE_MAX])
		return -EINVAL;
	return 0;
}

/*
 * A new queue @name in @ns, with @attr or the namespace's defaults, owned
 * by the caller; one reference for the name, one for the caller when
 * @out. 0, -EEXIST, -ENOSPC (queues_max), -EINVAL or -ENOMEM.
 */
static int mq_create(struct ipc_namespace *ns, const char *name, mode_t mode,
		     const struct mq_attr *attr, struct mqueue **out)
{
	const struct ir0_task_cred *cred = ir0_current_cred();
	struct mqueue *q = kcalloc(1, sizeof(*q));
	unsigned long flags;
	int ret = 0;

	if (!q)
		return -ENOMEM;
	q->name = kmalloc(strlen(name) + 1);
	if (!q->name)
	{
		kfree(q);
		return -ENOMEM;
	}
	strcpy(q->name, name);
	refcount_set(&q->count, out ? 2 : 1);
	q->ns = ns;
	q->mode = mode & 07777;
	q->uid = cred->euid;
	q->gid = cred->egid;
	q->atime = q->mtime = q->ctime = clock_get_current_time();
	init_waitqueue_head(&q->wait);
	flags = ir0_spin_lock_irqsave(&mq_lock);
	if (attr)
	{
		q->maxmsg = attr->mq_maxmsg;
		q->msgsize = attr->mq_msgsize;
	}
	else
	{
		q->maxmsg = (long)(ns->mq.limits[MQ_MSG_MAX] <
						   ns->mq.limits[MQ_MSG_DEFAULT] ?
					   ns->mq.limits[MQ_MSG_MAX] :
					   ns->mq.limits[MQ_MSG_DEFAULT]);
		q->msgsize = (long)(ns->mq.limits[MQ_MSGSIZE_MAX] <
						    ns->mq.limits[MQ_MSGSIZE_DEFAULT] ?
					    ns->mq.limits[MQ_MSGSIZE_MAX] :
					    ns->mq.limits[MQ_MSGSIZE_DEFAULT]);
	}
	if (mq_find(ns, name))
		ret = -EEXIST;
	else if (ns->mq.queues_count >= ns->mq.limits[MQ_QUEUES_MAX] &&
		 !capable(CAP_SYS_RESOURCE))
		ret = -ENOSPC;
	else
	{
		q->next = ns->mq.queues;
		ns->mq.queues = q;
		ns->mq.queues_count++;
	}
	ir0_spin_unlock_irqrestore(&mq_lock, flags);
	if (ret != 0)
	{
		kfree(q->name);
		kfree(q);
		return ret;
	}
	if (out)
		*out = q;
	return 0;
}

/* The queue as a file for generic_permission(). mq_lock held. */
static void mq_fill_stat(const struct mqueue *q, stat_t *st)
{
	memset(st, 0, sizeof(*st));
	st->st_mode = S_IFREG | q->mode;
	st->st_nlink = 1;
	st->st_uid = q->uid;
	st->st_gid = q->gid;
	st->st_size = MQ_FILENT_SIZE;
	st->st_atime = q->atime;
	st->st_mtime = q->mtime;
	st->st_ctime = q->ctime;
}

static int mq_permission(const struct mqueue *q, int mask)
{
	stat_t st;

	mq_fill_stat(q, &st);
	return generic_permission(ir0_current_cred(), &st, mask);
}

/*
 * A queue name from userspace: one component of at most NAME_MAX bytes
 * (Linux lookup_one_len()): -EACCES for "", ".", ".." or a '/', else
 * -ENAMETOOLONG or -EFAULT.
 */
static int mq_name_from_user(char *name, const char *uname)
{
	long n = strncpy_from_user(name, uname, MQ_NAME_MAX + 1);

	if (n < 0)
		return (int)n;
	if (n > MQ_NAME_MAX)
		return -ENAMETOOLONG;
	if (n == 0 || strcmp(name, ".") == 0 || strcmp(name, "..") == 0 ||
	    strchr(name, '/'))
		return -EACCES;
	return 0;
}

static int mq_install(struct mqueue *q, int flags)
{
	struct file *f;
	int fd;

	fd = get_unused_fd_flags(0, flags & O_CLOEXEC);
	if (fd < 0)
		return fd;
	f = file_alloc(&mq_fops, q, flags & (O_ACCMODE | O_NONBLOCK), NULL);
	if (!f)
	{
		put_unused_fd(fd);
		return -ENOMEM;
	}
	get_ipc_ns(q->ns);
	fd_install(fd, f);
	return fd;
}

/*
 * mq_open(3): the queue @name of the caller's IPC namespace, made with
 * O_CREAT (@mode less the umask, @attr or the defaults) when it does not
 * exist, as a new descriptor.
 */
int64_t sys_mq_open(const char *uname, int oflag, unsigned int mode,
		    const void *uattr)
{
	struct ipc_namespace *ns = current_ipc_ns();
	char name[MQ_NAME_MAX + 1];
	struct mq_attr attr;
	struct mqueue *q;
	unsigned long flags;
	int want;
	int ret;
	int fd;

	oflag = linux_open_flags_to_ir0(oflag);
	ret = mq_name_from_user(name, uname);
	if (ret != 0)
		return ret;
	if ((oflag & O_ACCMODE) == O_ACCMODE)
		return -EINVAL;
	want = (oflag & O_ACCMODE) == O_RDONLY ? ACCESS_READ :
	       (oflag & O_ACCMODE) == O_WRONLY ? ACCESS_WRITE :
						 ACCESS_READ | ACCESS_WRITE;
	if ((oflag & O_CREAT) && uattr)
	{
		if (copy_from_user(&attr, uattr, sizeof(attr)) != 0)
			return -EFAULT;
		ret = mq_attr_ok(ns, &attr);
		if (ret != 0)
			return ret;
	}
	for (;;)
	{
		flags = ir0_spin_lock_irqsave(&mq_lock);
		q = mq_find(ns, name);
		if (q)
			refcount_inc(&q->count);
		ir0_spin_unlock_irqrestore(&mq_lock, flags);
		if (q || !(oflag & O_CREAT))
			break;
		ret = mq_create(ns, name,
				(mode_t)mode & ~ir0_current_cred()->umask,
				uattr ? &attr : NULL, &q);
		if (ret == 0)
		{
			fd = mq_install(q, oflag);
			if (fd < 0)
				mq_put(q);
			return fd;
		}
		if (ret != -EEXIST)
			return ret;
		/* Another made it meanwhile: open that one. */
	}
	if (!q)
		return -ENOENT;
	if ((oflag & (O_CREAT | O_EXCL)) == (O_CREAT | O_EXCL))
		ret = -EEXIST;
	else
		ret = mq_permission(q, want);
	if (ret == 0)
		ret = mq_install(q, oflag);
	if (ret < 0)
		mq_put(q);
	return ret;
}

/*
 * Linux may_delete() in the sticky root: the queue's owner, the root's
 * (root), or CAP_FOWNER.
 */
static int mq_unlink_name(struct ipc_namespace *ns, const char *name)
{
	uid_t euid = ir0_current_cred()->euid;
	struct mqueue *q;
	unsigned long flags;
	int ret = 0;

	flags = ir0_spin_lock_irqsave(&mq_lock);
	q = mq_find(ns, name);
	if (!q)
		ret = -ENOENT;
	else if (euid != q->uid && euid != 0 && !capable(CAP_FOWNER))
		ret = -EPERM;
	else
		mq_unname(q);
	ir0_spin_unlock_irqrestore(&mq_lock, flags);
	if (ret == 0)
		mq_put(q);
	return ret;
}

/* mq_unlink(3): the name goes; the queue stays while it is open. */
int64_t sys_mq_unlink(const char *uname)
{
	char name[MQ_NAME_MAX + 1];
	int ret = mq_name_from_user(name, uname);

	return ret ? ret : mq_unlink_name(current_ipc_ns(), name);
}

/* The queue of the descriptor @fd, with @f to fput(), or NULL. */
static struct mqueue *mq_fget(int fd, struct file **f)
{
	*f = fget(fd);
	if (*f && (*f)->op == &mq_fops)
		return (*f)->private_data;
	if (*f)
		fput(*f);
	*f = NULL;
	return NULL;
}

/*
 * An absolute CLOCK_REALTIME timeout as a monotonic deadline: 0 (none
 * when @uabs is NULL), -EFAULT or -EINVAL (Linux prepare_timeout()).
 */
static int mq_deadline(const struct timespec *uabs, int *timed,
		       uint64_t *deadline)
{
	struct timespec ts;

	*timed = uabs != NULL;
	if (!uabs)
		return 0;
	if (copy_from_user(&ts, uabs, sizeof(ts)) != 0)
		return -EFAULT;
	return ir0_clock_deadline_ns(&ts, 1, 1, deadline);
}

/*
 * Linux __do_notify(): the first message of an empty queue nobody waits
 * for tells the registered process, once. mq_lock held; the owner to
 * signal, referenced, comes back through @owner.
 */
static void mq_take_notify(struct mqueue *q, process_t **owner)
{
	if (!q->notify_owner || q->curmsgs != 1 || q->receivers)
		return;
	if (q->notify_kind == MQ_SIGEV_SIGNAL)
		*owner = q->notify_owner;
	else
		mq_put_owner(q->notify_owner);
	q->notify_owner = NULL;
}

/* The SIGEV_SIGNAL of @q's notification to @owner, from the caller. */
static void mq_notify_send(process_t *owner, int signo, uint64_t value)
{
	process_t *cur = process_get_current();
	siginfo_t info;
	uint64_t flags;

	memset(&info, 0, sizeof(info));
	info.si_signo = signo;
	info.si_code = SI_MESGQ;
	info._sifields._rt.si_uid =
		from_kuid_munged(cur->user_ns, cur->uid);
	info._sifields._rt.si_value = value;
	flags = process_registry_lock();
	info._sifields._rt.si_pid =
		(int32_t)pid_nr_ns_locked(cur->tgid, task_active_pid_ns(owner));
	if (owner->lifecycle == PROCESS_LIFECYCLE_ALIVE)
		(void)send_signal_locked(signo, &info, owner, 1);
	process_registry_unlock(flags);
	put_task_struct(owner);
}

/* Put @m in @q by priority, FIFO within one. mq_lock held. */
static void mq_insert(struct mqueue *q, struct mq_msg *m)
{
	struct mq_msg **link = &q->msgs;

	while (*link && (*link)->prio >= m->prio)
		link = &(*link)->next;
	m->next = *link;
	*link = m;
	q->curmsgs++;
	q->qsize += m->len;
	q->mtime = q->ctime = clock_get_current_time();
}

static struct mq_msg *mq_remove(struct mqueue *q)
{
	struct mq_msg *m = q->msgs;

	q->msgs = m->next;
	q->curmsgs--;
	q->qsize -= m->len;
	q->atime = q->ctime = clock_get_current_time();
	return m;
}

/*
 * Linux wq_sleep(): wait on @q until @ready holds, then run @done, both
 * under mq_lock. 0, -EAGAIN for a nonblocking @f, -ETIMEDOUT, or
 * -ERESTARTSYS for a signal.
 */
static int mq_wait(struct mqueue *q, struct file *f, int timed,
		   uint64_t deadline, int receiver,
		   int (*ready)(const struct mqueue *q),
		   void (*done)(struct mqueue *q, void *arg), void *arg)
{
	process_t *cur = process_get_current();
	struct wait_queue_entry entry;
	unsigned long flags;
	int ret = 0;

	flags = ir0_spin_lock_irqsave(&mq_lock);
	if (ready(q))
	{
		done(q, arg);
		ir0_spin_unlock_irqrestore(&mq_lock, flags);
		return 0;
	}
	ir0_spin_unlock_irqrestore(&mq_lock, flags);
	if (file_nonblock(f))
		return -EAGAIN;
	init_waitqueue_entry(&entry, cur);
	add_wait_queue(&q->wait, &entry);
	if (timed)
		ir0_clock_wait_arm(cur, deadline);
	for (;;)
	{
		set_current_state(PROCESS_BLOCKED);
		flags = ir0_spin_lock_irqsave(&mq_lock);
		if (ready(q))
		{
			done(q, arg);
			ir0_spin_unlock_irqrestore(&mq_lock, flags);
			break;
		}
		q->receivers += receiver;
		ir0_spin_unlock_irqrestore(&mq_lock, flags);
		if (timed && ktime_get_ns() >= deadline)
			ret = -ETIMEDOUT;
		else if (signal_pending(cur))
			ret = -ERESTARTSYS;
		else
		{
			if (timed && !ir0_clock_wait_armed(cur))
				ir0_clock_wait_arm(cur, deadline);
			schedule();
		}
		flags = ir0_spin_lock_irqsave(&mq_lock);
		q->receivers -= receiver;
		ir0_spin_unlock_irqrestore(&mq_lock, flags);
		if (ret != 0)
			break;
	}
	__set_current_state(PROCESS_RUNNING);
	if (timed)
		ir0_clock_wait_disarm(cur);
	remove_wait_queue(&q->wait, &entry);
	return ret;
}

static int mq_has_room(const struct mqueue *q)
{
	return q->curmsgs < q->maxmsg;
}

static int mq_has_msg(const struct mqueue *q)
{
	return q->curmsgs > 0;
}

struct mq_send
{
	struct mq_msg *msg;
	process_t *owner;
	int signo;
	uint64_t value;
};

static void mq_do_send(struct mqueue *q, void *arg)
{
	struct mq_send *s = arg;

	mq_insert(q, s->msg);
	s->signo = q->notify_signo;
	s->value = q->notify_value;
	mq_take_notify(q, &s->owner);
	wake_up(&q->wait);
}

static void mq_do_receive(struct mqueue *q, void *arg)
{
	*(struct mq_msg **)arg = mq_remove(q);
	wake_up(&q->wait);
}

/* mq_timedsend(3): @len bytes at priority @prio, waiting for room. */
int64_t sys_mq_timedsend(int mqdes, const char *umsg, size_t len,
			 unsigned int prio, const struct timespec *uabs)
{
	struct file *f;
	struct mqueue *q;
	struct mq_send s = { 0 };
	uint64_t deadline = 0;
	int timed;
	int ret;

	if (prio >= MQ_PRIO_MAX)
		return -EINVAL;
	ret = mq_deadline(uabs, &timed, &deadline);
	if (ret != 0)
		return ret;
	q = mq_fget(mqdes, &f);
	if (!q || !file_writable(f))
		ret = -EBADF;
	else if (len > (size_t)q->msgsize)
		ret = -EMSGSIZE;
	else if (!(s.msg = kmalloc(sizeof(*s.msg) + len)))
		ret = -ENOMEM;
	else if (copy_from_user(s.msg->data, umsg, len) != 0)
		ret = -EFAULT;
	if (ret == 0)
	{
		s.msg->len = len;
		s.msg->prio = prio;
		ret = mq_wait(q, f, timed, deadline, 0, mq_has_room, mq_do_send,
			      &s);
	}
	if (ret != 0)
		kfree(s.msg);
	if (s.owner)
		mq_notify_send(s.owner, s.signo, s.value);
	if (f)
		fput(f);
	return ret;
}

/* mq_timedreceive(3): the oldest message of the highest priority. */
int64_t sys_mq_timedreceive(int mqdes, char *umsg, size_t len,
			    unsigned int *uprio, const struct timespec *uabs)
{
	struct file *f;
	struct mqueue *q;
	struct mq_msg *m = NULL;
	uint64_t deadline = 0;
	int timed;
	int64_t ret;

	ret = mq_deadline(uabs, &timed, &deadline);
	if (ret != 0)
		return ret;
	q = mq_fget(mqdes, &f);
	if (!q || !file_readable(f))
		ret = -EBADF;
	else if (len < (size_t)q->msgsize)
		ret = -EMSGSIZE;
	else
		ret = mq_wait(q, f, timed, deadline, 1, mq_has_msg,
			      mq_do_receive, &m);
	if (ret == 0)
	{
		/* Linux: a message that cannot be copied out is lost. */
		if (copy_to_user(umsg, m->data, m->len) != 0 ||
		    (uprio && copy_to_user(uprio, &m->prio, sizeof(m->prio))))
			ret = -EFAULT;
		else
			ret = (int64_t)m->len;
		kfree(m);
	}
	if (f)
		fput(f);
	return ret;
}

/*
 * mq_notify(3): the caller's process is told of the next message into an
 * empty queue (SIGEV_SIGNAL, SIGEV_NONE); NULL drops its registration.
 * SIGEV_THREAD needs a netlink socket, which IR0 has not: EINVAL.
 */
int64_t sys_mq_notify(int mqdes, const void *usev)
{
	process_t *cur = process_get_current();
	struct mq_sigevent ev;
	struct file *f;
	struct mqueue *q;
	process_t *leader = NULL;
	process_t *drop = NULL;
	unsigned long flags;
	int ret = 0;

	if (usev)
	{
		if (copy_from_user(&ev, usev, sizeof(ev)) != 0)
			return -EFAULT;
		if (ev.notify != MQ_SIGEV_SIGNAL && ev.notify != MQ_SIGEV_NONE)
			return -EINVAL;
		if (ev.notify == MQ_SIGEV_SIGNAL &&
		    (ev.signo <= 0 || ev.signo > _NSIG))
			return -EINVAL;
		leader = find_get_task_by_pid(cur->tgid);
		if (!leader)
			return -ESRCH;
	}
	q = mq_fget(mqdes, &f);
	if (!q)
	{
		mq_put_owner(leader);
		return -EBADF;
	}
	flags = ir0_spin_lock_irqsave(&mq_lock);
	if (!usev)
	{
		if (q->notify_owner && q->notify_owner->tgid == cur->tgid)
		{
			drop = q->notify_owner;
			q->notify_owner = NULL;
		}
	}
	else if (q->notify_owner)
		ret = -EBUSY;
	else
	{
		q->notify_owner = leader;
		leader = NULL;
		q->notify_kind = ev.notify;
		q->notify_signo = ev.signo;
		q->notify_value = ev.value;
	}
	ir0_spin_unlock_irqrestore(&mq_lock, flags);
	mq_put_owner(leader);
	mq_put_owner(drop);
	fput(f);
	return ret;
}

/*
 * mq_getsetattr(2): the limits and count of the queue and O_NONBLOCK of
 * the description, which @newattr may change (its only writable flag).
 */
int64_t sys_mq_getsetattr(int mqdes, const void *unew, void *uold)
{
	struct mq_attr attr;
	struct mq_attr old;
	struct file *f;
	struct mqueue *q;
	unsigned long flags;

	if (unew)
	{
		if (copy_from_user(&attr, unew, sizeof(attr)) != 0)
			return -EFAULT;
		if (attr.mq_flags & ~(long)IR0_O_NONBLOCK)
			return -EINVAL;
	}
	q = mq_fget(mqdes, &f);
	if (!q)
		return -EBADF;
	memset(&old, 0, sizeof(old));
	flags = ir0_spin_lock_irqsave(&mq_lock);
	old.mq_flags = f->flags & O_NONBLOCK;
	old.mq_maxmsg = q->maxmsg;
	old.mq_msgsize = q->msgsize;
	old.mq_curmsgs = q->curmsgs;
	if (unew)
		f->flags = (f->flags & ~O_NONBLOCK) |
			   ((attr.mq_flags & IR0_O_NONBLOCK) ? O_NONBLOCK : 0);
	ir0_spin_unlock_irqrestore(&mq_lock, flags);
	fput(f);
	if (uold && copy_to_user(uold, &old, sizeof(old)) != 0)
		return -EFAULT;
	return 0;
}

/* Linux mqueue_read_file(): the status line. mq_lock held. */
static int mq_status(const struct mqueue *q, char *buf, size_t count)
{
	pid_t pid = 0;

	if (q->notify_owner)
		pid = pid_vnr(q->notify_owner->tgid);
	return snprintf(buf, count,
			"QSIZE:%-10lu NOTIFY:%-5d SIGNO:%-5d NOTIFY_PID:%-6d\n",
			(unsigned long)q->qsize,
			q->notify_owner ? q->notify_kind : 0,
			q->notify_owner && q->notify_kind == MQ_SIGEV_SIGNAL ?
				q->notify_signo : 0,
			(int)pid);
}

/* How many of the @len bytes of a status line @offset leaves for @count. */
static size_t mq_left_at(size_t len, size_t count, off_t offset)
{
	if ((size_t)offset >= len)
		return 0;
	return len - (size_t)offset < count ? len - (size_t)offset : count;
}

static int64_t mq_file_read(struct file *f, void *buf, size_t count)
{
	struct mqueue *q = f->private_data;
	char text[MQ_FILENT_SIZE + 1];
	unsigned long flags;
	size_t n;
	int len;

	flags = ir0_spin_lock_irqsave(&mq_lock);
	len = mq_status(q, text, sizeof(text));
	ir0_spin_unlock_irqrestore(&mq_lock, flags);
	if (len > MQ_FILENT_SIZE)
		len = MQ_FILENT_SIZE;
	n = mq_left_at((size_t)len, count, (off_t)f->offset);
	if (n && copy_to_user(buf, text + f->offset, n) != 0)
		return -EFAULT;
	f->offset += n;
	return (int64_t)n;
}

/* Linux default_llseek() over the FILENT_SIZE of a queue file. */
static int64_t mq_file_llseek(struct file *f, off_t offset, int whence)
{
	return file_seek(f, MQ_FILENT_SIZE, offset, whence);
}

/* Linux mqueue_poll_file(). */
static unsigned int mq_file_poll(struct file *f, poll_table *pt)
{
	struct mqueue *q = f->private_data;
	unsigned long flags;
	unsigned int mask = 0;

	poll_wait(f, &q->wait, pt);
	flags = ir0_spin_lock_irqsave(&mq_lock);
	if (q->curmsgs)
		mask |= POLL_READABLE;
	if (q->curmsgs < q->maxmsg)
		mask |= POLLOUT | POLLWRNORM;
	ir0_spin_unlock_irqrestore(&mq_lock, flags);
	return mask;
}

/* Linux mqueue_flush_file(): the owner's close drops its notification. */
static void mq_file_flush(struct file *f, struct files_struct *files)
{
	struct mqueue *q = f->private_data;
	process_t *drop = NULL;
	unsigned long flags;

	(void)files;
	flags = ir0_spin_lock_irqsave(&mq_lock);
	if (q->notify_owner &&
	    q->notify_owner->tgid == process_get_current()->tgid)
	{
		drop = q->notify_owner;
		q->notify_owner = NULL;
	}
	ir0_spin_unlock_irqrestore(&mq_lock, flags);
	mq_put_owner(drop);
}

static int mq_file_getattr(struct file *f, stat_t *st)
{
	unsigned long flags = ir0_spin_lock_irqsave(&mq_lock);

	mq_fill_stat(f->private_data, st);
	ir0_spin_unlock_irqrestore(&mq_lock, flags);
	return 0;
}

/* /proc/<pid>/fd: the queue by its name in the mqueue root. */
static int mq_file_dname(struct file *f, char *buf, size_t count)
{
	const struct mqueue *q = f->private_data;

	return snprintf(buf, count, "/%s", q->name);
}

static void mq_file_release(struct file *f)
{
	struct mqueue *q = f->private_data;
	struct ipc_namespace *ns = q->ns;

	mq_put(q);
	put_ipc_ns(ns);
}

static const struct file_operations mq_fops = {
	.type = FILE_MQUEUE,
	.name = "mqueue",
	.read = mq_file_read,
	.llseek = mq_file_llseek,
	.poll = mq_file_poll,
	.flush = mq_file_flush,
	.getattr = mq_file_getattr,
	.dname = mq_file_dname,
	.release = mq_file_release,
};

/* The mqueue filesystem's view (mqueue.h). */

int mq_ns_stat(struct ipc_namespace *ns, const char *name, stat_t *st)
{
	struct mqueue *q;
	unsigned long flags;
	int ret = 0;

	if (!name[0])
	{
		memset(st, 0, sizeof(*st));
		st->st_mode = S_IFDIR | 01777;
		st->st_nlink = 2;
		st->st_atime = st->st_mtime = st->st_ctime =
			clock_get_current_time();
		return 0;
	}
	flags = ir0_spin_lock_irqsave(&mq_lock);
	q = mq_find(ns, name);
	if (q)
		mq_fill_stat(q, st);
	else
		ret = -ENOENT;
	ir0_spin_unlock_irqrestore(&mq_lock, flags);
	return ret;
}

int mq_ns_list(struct ipc_namespace *ns,
	       int (*emit)(void *ctx, const char *name), void *ctx)
{
	struct mqueue *q;
	unsigned long flags;
	int n = 0;

	flags = ir0_spin_lock_irqsave(&mq_lock);
	for (q = ns->mq.queues; q && !emit(ctx, q->name); q = q->next)
		n++;
	ir0_spin_unlock_irqrestore(&mq_lock, flags);
	return n;
}

int mq_ns_create(struct ipc_namespace *ns, const char *name, mode_t mode)
{
	return mq_create(ns, name, mode, NULL, NULL);
}

int mq_ns_unlink(struct ipc_namespace *ns, const char *name)
{
	return mq_unlink_name(ns, name);
}

int mq_ns_read(struct ipc_namespace *ns, const char *name, void *buf,
	       size_t count, size_t *done, off_t offset)
{
	char text[MQ_FILENT_SIZE + 1];
	struct mqueue *q;
	unsigned long flags;
	int len = -ENOENT;

	*done = 0;
	if (offset < 0)
		return -EINVAL;
	flags = ir0_spin_lock_irqsave(&mq_lock);
	q = mq_find(ns, name);
	if (q)
		len = mq_status(q, text, sizeof(text));
	ir0_spin_unlock_irqrestore(&mq_lock, flags);
	if (len < 0)
		return len;
	if (len > MQ_FILENT_SIZE)
		len = MQ_FILENT_SIZE;
	*done = mq_left_at((size_t)len, count, offset);
	memcpy(buf, text + offset, *done);
	return 0;
}

int mq_ns_chmod(struct ipc_namespace *ns, const char *name, mode_t mode)
{
	struct mqueue *q;
	unsigned long flags;
	int ret = 0;

	flags = ir0_spin_lock_irqsave(&mq_lock);
	q = mq_find(ns, name);
	if (q)
	{
		q->mode = mode & 07777;
		q->ctime = clock_get_current_time();
	}
	else
		ret = -ENOENT;
	ir0_spin_unlock_irqrestore(&mq_lock, flags);
	return ret;
}

int mq_ns_chown(struct ipc_namespace *ns, const char *name, uid_t uid,
		gid_t gid)
{
	struct mqueue *q;
	unsigned long flags;
	int ret = 0;

	flags = ir0_spin_lock_irqsave(&mq_lock);
	q = mq_find(ns, name);
	if (q)
	{
		if (uid != (uid_t)-1)
			q->uid = uid;
		if (gid != (gid_t)-1)
			q->gid = gid;
		q->ctime = clock_get_current_time();
	}
	else
		ret = -ENOENT;
	ir0_spin_unlock_irqrestore(&mq_lock, flags);
	return ret;
}
