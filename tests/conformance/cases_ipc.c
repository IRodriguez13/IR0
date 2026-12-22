/* SPDX-License-Identifier: GPL-3.0-only */
/**
 * IR0 Kernel — Conformance suite
 * Copyright (C) 2026  Iván Rodriguez
 *
 * File: cases_ipc.c
 * Description: System V semaphores and message queues, as Linux runs them
 *              (semget(2), semop(2), semctl(2), msgget(2), msgop(2),
 *              msgctl(2)).
 */

#include "conf.h"
#include <signal.h>
#include <sys/ipc.h>
#include <sys/msg.h>
#include <sys/sem.h>
#include <sys/time.h>

#define WAIT_MS 5000L
/* VM, FS, FILES, SIGHAND, THREAD and SYSVSEM: what a thread library asks. */
#define THREAD_SEM_FLAGS 0x00050f00UL
/* Linux <linux/msg.h>, not in every libc. */
#define CONF_MSG_COPY 040000
#define CONF_SEMVMX 32767

struct conf_msg
{
	long type;
	char text[64];
};

static long sem_val(long id, int num)
{
	return S4(SYS_semctl, id, num, GETVAL, 0);
}

static long sem_op1(long id, int num, int op, int flg)
{
	struct sembuf sop = { (unsigned short)num, (short)op, (short)flg };

	return S3(SYS_semop, id, &sop, 1);
}

static void on_alarm(int sig)
{
	(void)sig;
}

/* Wait until semaphore @num of @id has @want sleepers (GETNCNT/GETZCNT). */
static int sem_sleepers(long id, int num, int cmd, long want)
{
	long until = rt_now_ms() + WAIT_MS;

	while (S4(SYS_semctl, id, num, cmd, 0) != want)
	{
		if (rt_now_ms() > until)
			return 0;
		rt_sleep_ms(5);
	}
	return 1;
}

int sem_values_and_keys(void)
{
	const long key = 0x49523053;
	unsigned short all[3] = { 4, 5, 6 };
	unsigned short got[3] = { 0, 0, 0 };
	struct semid_ds ds;
	struct sembuf many[2] = { { 0, 1, 0 }, { 3, 1, 0 } };
	long id;

	OK(id, S3(SYS_semget, key, 3, IPC_CREAT | IPC_EXCL | 0640));
	EXPECT(S3(SYS_semget, key, 2, 0), id);
	EXPECT_ERR(S3(SYS_semget, key, 4, 0), EINVAL);
	EXPECT_ERR(S3(SYS_semget, key, 3, IPC_CREAT | IPC_EXCL), EEXIST);
	EXPECT_ERR(S3(SYS_semget, IPC_PRIVATE, 0, IPC_CREAT), EINVAL);

	EXPECT(S4(SYS_semctl, id, 1, GETVAL, 0), 0);
	EXPECT(S4(SYS_semctl, id, 1, SETVAL, 9), 0);
	EXPECT(sem_val(id, 1), 9);
	EXPECT(S4(SYS_semctl, id, 1, GETPID, 0), S0(SYS_getpid));
	EXPECT_ERR(S4(SYS_semctl, id, 1, SETVAL, CONF_SEMVMX + 1), ERANGE);
	EXPECT_ERR(S4(SYS_semctl, id, 3, GETVAL, 0), EINVAL);
	EXPECT(S4(SYS_semctl, id, 0, SETALL, all), 0);
	EXPECT(S4(SYS_semctl, id, 0, GETALL, got), 0);
	CHECK(got[0] == 4 && got[1] == 5 && got[2] == 6);

	EXPECT(S4(SYS_semctl, id, 0, IPC_STAT, &ds), 0);
	CHECK(ds.sem_nsems == 3 && (ds.sem_perm.mode & 0777) == 0640);
	CHECK(ds.sem_ctime != 0 && ds.sem_otime == 0);
	EXPECT(sem_op1(id, 2, -6, 0), 0);
	EXPECT(S4(SYS_semctl, id, 0, IPC_STAT, &ds), 0);
	CHECK(ds.sem_otime != 0);

	/* An operation past the set, none at all, or too many. */
	EXPECT_ERR(S3(SYS_semop, id, many, 2), EFBIG);
	EXPECT(sem_val(id, 0), 4);
	EXPECT_ERR(S3(SYS_semop, id, many, 0), EINVAL);
	EXPECT_ERR(S3(SYS_semop, id, many, 501), E2BIG);
	EXPECT_ERR(sem_op1(id, 0, CONF_SEMVMX, 0), ERANGE);

	EXPECT(S4(SYS_semctl, id, 0, IPC_RMID, 0), 0);
	EXPECT_ERR(sem_op1(id, 0, 1, 0), EINVAL);
	EXPECT_ERR(S3(SYS_semget, key, 3, 0), ENOENT);
	return CONF_PASS;
}

/* All the operations of one call or none; a sleeper wakes on a change. */
int sem_wait_and_wake(void)
{
	struct sembuf both[2] = { { 0, -1, 0 }, { 1, -1, IPC_NOWAIT } };
	struct timespec short_wait = { 0, 60 * 1000000L };
	int status = 0;
	long start;
	long down;
	long zero;
	long id;

	OK(id, S3(SYS_semget, IPC_PRIVATE, 2, IPC_CREAT | 0600));
	EXPECT(S4(SYS_semctl, id, 0, SETVAL, 1), 0);
	EXPECT_ERR(S3(SYS_semop, id, both, 2), EAGAIN);
	EXPECT(sem_val(id, 0), 1);
	both[1].sem_flg = 0;
	start = rt_now_ms();
	EXPECT_ERR(S4(SYS_semtimedop, id, both, 2, &short_wait), EAGAIN);
	CHECK(rt_now_ms() - start >= 50);
	EXPECT(sem_val(id, 0), 1);

	OK(down, rt_fork());
	if (down == 0)
		rt_exit(sem_op1(id, 1, -1, 0) == 0 ? 0 : 1);
	OK(zero, rt_fork());
	if (zero == 0)
		rt_exit(sem_op1(id, 0, 0, 0) == 0 ? 0 : 1);
	CHECK(sem_sleepers(id, 1, GETNCNT, 1));
	CHECK(sem_sleepers(id, 0, GETZCNT, 1));
	EXPECT(rt_wait(down, &status, WNOHANG), 0);

	EXPECT(sem_op1(id, 0, -1, 0), 0);
	EXPECT(conf_child_status(zero, &status, WAIT_MS), zero);
	EXPECT(status, 0);
	EXPECT(sem_op1(id, 1, 1, 0), 0);
	EXPECT(conf_child_status(down, &status, WAIT_MS), down);
	EXPECT(status, 0);
	EXPECT(sem_val(id, 1), 0);
	EXPECT(S4(SYS_semctl, id, 1, GETPID, 0), down);
	EXPECT(S4(SYS_semctl, id, 1, GETNCNT, 0), 0);
	EXPECT(S4(SYS_semctl, id, 0, IPC_RMID, 0), 0);
	return CONF_PASS;
}

/* A removed set wakes its sleepers with EIDRM; a signal with EINTR. */
int sem_sleep_ends(void)
{
	struct itimerval soon = { { 0, 0 }, { 0, 50000 } };
	int status = 0;
	long pid;
	long id;
	long r;

	OK(id, S3(SYS_semget, IPC_PRIVATE, 1, IPC_CREAT | 0600));
	OK(pid, rt_fork());
	if (pid == 0)
		rt_exit(sem_op1(id, 0, -1, 0) == -EIDRM ? 0 : 1);
	CHECK(sem_sleepers(id, 0, GETNCNT, 1));
	EXPECT(S4(SYS_semctl, id, 0, IPC_RMID, 0), 0);
	EXPECT(conf_child_status(pid, &status, WAIT_MS), pid);
	EXPECT(status, 0);

	/* Linux: semop(2) is never restarted, even with SA_RESTART. */
	OK(id, S3(SYS_semget, IPC_PRIVATE, 1, IPC_CREAT | 0600));
	OK(r, rt_sigaction(SIGALRM, on_alarm, SA_RESTART, 0));
	EXPECT(S3(SYS_setitimer, ITIMER_REAL, &soon, 0), 0);
	EXPECT_ERR(sem_op1(id, 0, -1, 0), EINTR);
	EXPECT(S4(SYS_semctl, id, 0, GETNCNT, 0), 0);
	EXPECT(S4(SYS_semctl, id, 0, IPC_RMID, 0), 0);
	return CONF_PASS;
}

/* SEM_UNDO: the adjustments go back when the process ends. */
int sem_undo_on_exit(void)
{
	int status = 0;
	long pid;
	long id;

	OK(id, S3(SYS_semget, IPC_PRIVATE, 2, IPC_CREAT | 0600));
	EXPECT(S4(SYS_semctl, id, 1, SETVAL, 1), 0);
	OK(pid, rt_fork());
	if (pid == 0)
	{
		if (sem_op1(id, 0, 2, SEM_UNDO) != 0 ||
		    sem_op1(id, 1, -1, SEM_UNDO) != 0 ||
		    sem_op1(id, 0, 1, 0) != 0)
			rt_exit(1);
		rt_exit(sem_val(id, 0) == 3 && sem_val(id, 1) == 0 ? 0 : 2);
	}
	EXPECT(conf_child_status(pid, &status, WAIT_MS), pid);
	EXPECT(status, 0);
	EXPECT(sem_val(id, 0), 1);
	EXPECT(sem_val(id, 1), 1);
	EXPECT(S4(SYS_semctl, id, 0, GETPID, 0), pid);

	/* SETVAL drops what an undo record had for that semaphore. */
	OK(pid, rt_fork());
	if (pid == 0)
	{
		if (sem_op1(id, 0, 3, SEM_UNDO) != 0 ||
		    S4(SYS_semctl, id, 0, SETVAL, 5) != 0)
			rt_exit(1);
		rt_exit(0);
	}
	EXPECT(conf_child_status(pid, &status, WAIT_MS), pid);
	EXPECT(status, 0);
	EXPECT(sem_val(id, 0), 5);

	/* At exit a value is clamped at 0, never an error. */
	OK(pid, rt_fork());
	if (pid == 0)
	{
		/* 5 + 2 - 7 = 0; the exit takes 2 more and stops at 0. */
		if (sem_op1(id, 0, 2, SEM_UNDO) != 0 ||
		    sem_op1(id, 0, -7, 0) != 0 ||
		    sem_op1(id, 1, 1, SEM_UNDO) != 0)
			rt_exit(1);
		rt_exit(0);
	}
	EXPECT(conf_child_status(pid, &status, WAIT_MS), pid);
	EXPECT(status, 0);
	EXPECT(sem_val(id, 0), 0);
	EXPECT(sem_val(id, 1), 1);
	EXPECT(S4(SYS_semctl, id, 0, IPC_RMID, 0), 0);
	return CONF_PASS;
}

static volatile long g_undo_set;
static volatile int g_undo_done;

static int undo_in_thread(void *arg)
{
	(void)arg;
	g_undo_done = sem_op1(g_undo_set, 0, 1, SEM_UNDO) == 0 ? 1 : 2;
	return 0;
}

/* CLONE_SYSVSEM: the threads share one record, applied at the last exit. */
int sem_undo_shared_by_threads(void)
{
	static char stack[16384] __attribute__((aligned(16)));
	int status = 0;
	long pid;
	long id;

	OK(id, S3(SYS_semget, IPC_PRIVATE, 1, IPC_CREAT | 0600));
	g_undo_set = id;
	OK(pid, rt_fork());
	if (pid == 0)
	{
		long until = rt_now_ms() + WAIT_MS;

		if (rt_clone_fn(THREAD_SEM_FLAGS, stack + sizeof(stack),
				undo_in_thread, 0) < 0)
			rt_exit(1);
		while (!g_undo_done && rt_now_ms() < until)
			rt_sleep_ms(5);
		/* Let the thread finish its exit, then look. */
		rt_sleep_ms(50);
		rt_exit(g_undo_done == 1 && sem_val(id, 0) == 1 ? 0 : 2);
	}
	EXPECT(conf_child_status(pid, &status, WAIT_MS), pid);
	EXPECT(status, 0);
	EXPECT(sem_val(id, 0), 0);
	EXPECT(S4(SYS_semctl, id, 0, IPC_RMID, 0), 0);
	return CONF_PASS;
}

int sem_info_limits(void)
{
	struct seminfo info;
	long id;

	OK(id, S3(SYS_semget, IPC_PRIVATE, 4, IPC_CREAT | 0600));
	CHECK(S4(SYS_semctl, 0, 0, IPC_INFO, &info) >= 0);
	CHECK(info.semmsl == 32000 && info.semopm == 500 &&
	      info.semvmx == CONF_SEMVMX && info.semmni == 32000);
	CHECK(S4(SYS_semctl, 0, 0, SEM_INFO, &info) >= 0);
	CHECK(info.semusz >= 1 && info.semaem >= 4);
	EXPECT(S4(SYS_semctl, id, 0, IPC_RMID, 0), 0);
	return CONF_PASS;
}

static long msg_send(long id, long type, const char *text, int flg)
{
	struct conf_msg m;
	size_t n = rt_strlen(text);

	m.type = type;
	rt_copy(m.text, text, n);
	return S4(SYS_msgsnd, id, &m, n, flg);
}

/* What msgrcv(2) of @type returns, its type and text in @m. */
static long msg_recv(long id, struct conf_msg *m, size_t size, long type,
		     int flg)
{
	rt_fill(m, 0, sizeof(*m));
	return S5(SYS_msgrcv, id, m, size, type, flg);
}

int msg_send_and_pick(void)
{
	struct msqid_ds ds;
	struct conf_msg m;
	long id;

	OK(id, S2(SYS_msgget, IPC_PRIVATE, IPC_CREAT | 0600));
	EXPECT(msg_send(id, 3, "three", 0), 0);
	EXPECT(msg_send(id, 1, "one", 0), 0);
	EXPECT(msg_send(id, 2, "two", 0), 0);
	EXPECT(msg_send(id, 3, "again", 0), 0);
	EXPECT(S3(SYS_msgctl, id, IPC_STAT, &ds), 0);
	CHECK(ds.msg_qnum == 4 && ds.msg_cbytes == 16 &&
	      ds.msg_qbytes == 16384 && ds.msg_lspid == S0(SYS_getpid));

	/* MSG_COPY: by index, and the message stays. */
	EXPECT(msg_recv(id, &m, 64, 1, IPC_NOWAIT | CONF_MSG_COPY), 3);
	CHECK(m.type == 1 && rt_memeq(m.text, "one", 3));
	EXPECT_ERR(msg_recv(id, &m, 64, 4, IPC_NOWAIT | CONF_MSG_COPY), ENOMSG);

	EXPECT(msg_recv(id, &m, 64, -2, 0), 3);
	CHECK(m.type == 1 && rt_memeq(m.text, "one", 3));
	EXPECT(msg_recv(id, &m, 64, 3, MSG_EXCEPT), 3);
	CHECK(m.type == 2 && rt_memeq(m.text, "two", 3));
	EXPECT_ERR(msg_recv(id, &m, 2, 3, 0), E2BIG);
	EXPECT(msg_recv(id, &m, 2, 3, MSG_NOERROR), 2);
	CHECK(m.type == 3 && rt_memeq(m.text, "th\0", 3));
	EXPECT(msg_recv(id, &m, 64, 0, 0), 5);
	CHECK(m.type == 3 && rt_memeq(m.text, "again", 5));
	EXPECT_ERR(msg_recv(id, &m, 64, 0, IPC_NOWAIT), ENOMSG);
	EXPECT(S3(SYS_msgctl, id, IPC_STAT, &ds), 0);
	CHECK(ds.msg_qnum == 0 && ds.msg_cbytes == 0 &&
	      ds.msg_lrpid == S0(SYS_getpid) && ds.msg_rtime != 0);

	EXPECT_ERR(msg_send(id, 0, "x", 0), EINVAL);
	EXPECT_ERR(S4(SYS_msgsnd, id, &m, 8193, 0), EINVAL);
	EXPECT(S3(SYS_msgctl, id, IPC_RMID, 0), 0);
	EXPECT_ERR(msg_send(id, 1, "x", 0), EINVAL);
	return CONF_PASS;
}

/* A full queue makes a sender wait; an empty one, a receiver. */
int msg_queue_waits(void)
{
	struct msqid_ds ds;
	struct conf_msg m;
	int status = 0;
	long pid;
	long id;

	OK(id, S2(SYS_msgget, IPC_PRIVATE, IPC_CREAT | 0600));
	EXPECT(S3(SYS_msgctl, id, IPC_STAT, &ds), 0);
	ds.msg_qbytes = 8;
	EXPECT(S3(SYS_msgctl, id, IPC_SET, &ds), 0);
	EXPECT(msg_send(id, 1, "12345678", 0), 0);
	EXPECT_ERR(msg_send(id, 1, "9", IPC_NOWAIT), EAGAIN);

	OK(pid, rt_fork());
	if (pid == 0)
		rt_exit(msg_send(id, 2, "9", 0) == 0 ? 0 : 1);
	rt_sleep_ms(50);
	EXPECT(rt_wait(pid, &status, WNOHANG), 0);
	EXPECT(msg_recv(id, &m, 64, 1, 0), 8);
	EXPECT(conf_child_status(pid, &status, WAIT_MS), pid);
	EXPECT(status, 0);

	/* A receiver of type 5 lets type 4 pass and takes its own. */
	OK(pid, rt_fork());
	if (pid == 0)
		rt_exit(msg_recv(id, &m, 64, 5, 0) == 4 && m.type == 5 &&
				rt_memeq(m.text, "five", 4) ? 0 : 1);
	rt_sleep_ms(50);
	EXPECT(msg_send(id, 4, "four", 0), 0);
	rt_sleep_ms(50);
	EXPECT(rt_wait(pid, &status, WNOHANG), 0);
	EXPECT(msg_recv(id, &m, 64, 2, 0), 1);
	EXPECT(msg_send(id, 5, "five", 0), 0);
	EXPECT(conf_child_status(pid, &status, WAIT_MS), pid);
	EXPECT(status, 0);
	EXPECT(msg_recv(id, &m, 64, 4, IPC_NOWAIT), 4);

	/* Removal wakes a receiver with EIDRM. */
	OK(pid, rt_fork());
	if (pid == 0)
		rt_exit(msg_recv(id, &m, 64, 0, 0) == -EIDRM ? 0 : 1);
	rt_sleep_ms(50);
	EXPECT(S3(SYS_msgctl, id, IPC_RMID, 0), 0);
	EXPECT(conf_child_status(pid, &status, WAIT_MS), pid);
	EXPECT(status, 0);
	return CONF_PASS;
}

int msg_info_limits(void)
{
	struct msginfo info;
	long id;

	OK(id, S2(SYS_msgget, IPC_PRIVATE, IPC_CREAT | 0600));
	EXPECT(msg_send(id, 1, "abc", 0), 0);
	CHECK(S3(SYS_msgctl, 0, IPC_INFO, &info) >= 0);
	CHECK(info.msgmax == 8192 && info.msgmnb == 16384 &&
	      info.msgmni == 32000);
	CHECK(S3(SYS_msgctl, 0, MSG_INFO, &info) >= 0);
	CHECK(info.msgpool >= 1 && info.msgmap >= 1 && info.msgtql >= 3);
	EXPECT(S3(SYS_msgctl, id, IPC_RMID, 0), 0);
	return CONF_PASS;
}
