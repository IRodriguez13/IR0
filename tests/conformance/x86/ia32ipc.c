/* SPDX-License-Identifier: GPL-3.0-only */
/*
 * System V IPC, the numbers of a file system, record locks and limits of a
 * static i386 program, for cases_x86_ia32.c: argv[1] says which part to run.
 */

#include "ia32.h"
#include <linux/ipc.h>

#define EAGAIN_		11
#define EFAULT_		14
#define EINVAL_		22
#define ENOSYS_		38
#define ENOMSG_		42
#define EOVERFLOW_	75

#define RW		0600
#define IPC_NOWAIT_	04000
#define GETVAL_		12
#define SETVAL_		16
#define SHM_INFO_	14
#define GUARD		0x5a5a5a5aU
#define BAD		0xfffffff8U
#define MS		1000000
#define LOCK_FILE	"ia32ipc.tmp"

#define IPC2(nr, a, b, c, p, e) SC(__NR_ipc, nr, a, b, c, p, e)

struct perm
{
	int32_t key;
	uint32_t uid;
	uint32_t gid;
	uint32_t cuid;
	uint32_t cgid;
	uint16_t mode;
	uint16_t pad1;
	uint16_t seq;
	uint16_t pad2;
	uint32_t unused[2];
};

struct semds
{
	struct perm perm;
	uint32_t otime[2];
	uint32_t ctime[2];
	uint32_t nsems;
	uint32_t unused[2];
	uint32_t guard;
};

struct msgds
{
	struct perm perm;
	uint32_t stime[2];
	uint32_t rtime[2];
	uint32_t ctime[2];
	uint32_t cbytes;
	uint32_t qnum;
	uint32_t qbytes;
	int32_t lspid;
	int32_t lrpid;
	uint32_t unused[2];
	uint32_t guard;
};

struct shmds
{
	struct perm perm;
	uint32_t segsz;
	uint32_t atime[2];
	uint32_t dtime[2];
	uint32_t ctime[2];
	int32_t cpid;
	int32_t lpid;
	uint32_t nattch;
	uint32_t unused[2];
	uint32_t guard;
};

struct sembuf32
{
	uint16_t num;
	int16_t op;
	int16_t flg;
};

struct msgbuf32
{
	int32_t type;
	char text[12];
};

struct flock32
{
	int16_t type;
	int16_t whence;
	int32_t start;
	int32_t len;
	int32_t pid;
	uint32_t guard;
};

struct flock64_32
{
	int16_t type;
	int16_t whence;
	uint32_t start[2];
	uint32_t len[2];
	int32_t pid;
	uint32_t guard;
};

__asm__(".text\n"
	".globl _start\n"
	"_start:\n"
	"	mov %esp, %eax\n"
	"	and $-16, %esp\n"
	"	sub $12, %esp\n"
	"	push %eax\n"
	"	call start_c\n"
	"	hlt\n");

static uint32_t now(void)
{
	return (uint32_t)SC3(__NR_time, 0, 0, 0);
}

/* The semaphores, @old: by ipc(2) and not by the direct calls. */
static long semctl(int old, long id, long num, long cmd, long arg)
{
	if (old)
		return IPC2(SEMCTL, id, num, cmd | IPC_64, &arg, 0);
	return SC(__NR_semctl, id, num, cmd, arg, 0, 0);
}

static void run_sem(void)
{
	struct sembuf32 op = { 0, 1, 0 };
	struct semds ds;
	int32_t t32[2] = { 0, 20 * MS };
	long id;
	int old;

	for (old = 0; old < 2; old++)
	{
		id = old ? IPC2(SEMGET, 0, 2, RW, 0, 0)
			 : SC3(__NR_semget, 0, 2, RW);
		CHECK(id >= 0);
		CHECK(IPC2(SEMOP, id, 1, 0, &op, 0) == 0);
		CHECK(semctl(old, id, 0, GETVAL_, 0) == 1);
		CHECK(semctl(old, id, 1, SETVAL_, 7) == 0);
		CHECK(semctl(old, id, 1, GETVAL_, 0) == 7);
		ds.guard = GUARD;
		CHECK(semctl(old, id, 0, IPC_STAT, (long)&ds) == 0);
		CHECK(ds.nsems == 2 && ds.guard == GUARD);
		CHECK((ds.perm.mode & 0777) == RW && ds.perm.key == 0);
		CHECK(ds.ctime[1] == 0 && now() - ds.ctime[0] < 5);
		CHECK(ds.otime[1] == 0 && now() - ds.otime[0] < 5);
		ds.perm.mode = 0640;
		CHECK(semctl(old, id, 0, IPC_SET, (long)&ds) == 0);
		CHECK(semctl(old, id, 0, IPC_STAT, (long)&ds) == 0);
		CHECK((ds.perm.mode & 0777) == 0640);
		CHECK(semctl(old, id, 0, IPC_STAT, BAD) == -EFAULT_);
		op.num = 0;
		op.op = -5;
		CHECK(IPC2(SEMTIMEDOP, id, 1, 0, &op, t32) == -EAGAIN_);
		op.op = 1;
		CHECK(semctl(old, id, 0, IPC_RMID, 0) == 0);
		CHECK(semctl(old, id, 0, IPC_STAT, (long)&ds) == -EINVAL_);
	}
	CHECK(IPC2(SEMCTL, 0, 0, IPC_STAT | IPC_64, 0, 0) == -EINVAL_);
	CHECK(IPC2(SEMCTL, 0, 0, IPC_STAT | IPC_64, BAD + 6, 0) == -EFAULT_);
}

static void run_msg(void)
{
	struct msgbuf32 out = { 0x7ffffff0, "hello" };
	struct msgbuf32 in[2];
	struct msgds ds;
	struct
	{
		struct msgbuf32 *msgp;
		int32_t type;
	} kludge = { in, 0 };
	long id = SC3(__NR_msgget, 0, RW, 0);
	int i;

	CHECK(id >= 0);
	for (i = 0; i < 3; i++)
	{
		in[0].type = 0;
		in[0].text[5] = 'G';
		in[1].type = (int32_t)GUARD;
		if (i == 0)
		{
			CHECK(SC(__NR_msgsnd, id, &out, 5, 0, 0, 0) == 0);
			CHECK(SC(__NR_msgrcv, id, in, 12, 0, 0, 0) == 5);
		}
		else if (i == 1)
		{
			CHECK(IPC2(MSGSND, id, 5, 0, &out, 0) == 0);
			CHECK(IPC2(MSGRCV, id, 12, 0, &kludge, 0) == 5);
		}
		else
		{
			CHECK(IPC2(MSGSND, id, 5, 0, &out, 0) == 0);
			/* Any type up to that one. */
			CHECK(IPC2(MSGRCV | 1 << 16, id, 12, 0, in,
				   -0x7ffffff0) == 5);
		}
		CHECK(in[0].type == 0x7ffffff0 && in[0].text[4] == 'o' &&
		      in[0].text[5] == 'G');
	}
	CHECK(SC(__NR_msgrcv, id, in, 12, -3, IPC_NOWAIT_, 0) == -ENOMSG_);
	CHECK(SC(__NR_msgrcv, id, in, -1, 0, IPC_NOWAIT_, 0) == -EINVAL_);
	out.type = -1;
	CHECK(SC(__NR_msgsnd, id, &out, 5, 0, 0, 0) == -EINVAL_);
	CHECK(SC(__NR_msgsnd, id, BAD + 4, 5, 0, 0, 0) == -EFAULT_);
	out.type = 3;
	CHECK(SC(__NR_msgsnd, id, &out, 5, 0, 0, 0) == 0);
	ds.guard = GUARD;
	CHECK(SC3(__NR_msgctl, id, IPC_STAT, &ds) == 0);
	CHECK(ds.qnum == 1 && ds.cbytes == 5 && ds.qbytes >= 16384);
	CHECK(ds.lspid == SC3(__NR_getpid, 0, 0, 0) && ds.lrpid == ds.lspid);
	CHECK(ds.guard == GUARD && ds.stime[1] == 0 && now() - ds.stime[0] < 5);
	ds.qbytes = 100;
	CHECK(IPC2(MSGCTL, id, IPC_SET | IPC_64, 0, &ds, 0) == 0);
	CHECK(IPC2(MSGCTL, id, IPC_STAT | IPC_64, 0, &ds, 0) == 0);
	CHECK(ds.qbytes == 100 && ds.guard == GUARD);
	CHECK(IPC2(MSGCTL, id, IPC_RMID, 0, 0, 0) == 0);
}

static void run_shm(void)
{
	uint32_t info[7];
	struct shmds ds;
	uint32_t *mem;
	uint32_t *mem2 = 0;
	long id = SC3(__NR_shmget, 0, 8192, RW);

	CHECK(id >= 0);
	mem = (uint32_t *)SC3(__NR_shmat, id, 0, 0);
	CHECK((uint32_t)mem < 0xffffe000U);
	CHECK(IPC2(SHMAT, id, 0, &mem2, 0, 0) == 0);
	CHECK(mem2 != 0 && mem2 != mem);
	mem[2000] = 0x1234;
	CHECK(mem2[2000] == 0x1234);
	ds.guard = GUARD;
	CHECK(SC3(__NR_shmctl, id, IPC_STAT, &ds) == 0);
	CHECK(ds.segsz == 8192 && ds.nattch == 2 && ds.guard == GUARD);
	CHECK(ds.cpid == SC3(__NR_getpid, 0, 0, 0));
	CHECK(ds.atime[1] == 0 && now() - ds.atime[0] < 5);
	info[6] = GUARD;
	CHECK(SC3(__NR_shmctl, 0, SHM_INFO_, info) >= 0);
	CHECK(info[0] >= 1 && info[1] >= 2 && info[6] == GUARD);
	CHECK(IPC2(SHMAT, id, 0, BAD + 6, 0, 0) == -EFAULT_);
	CHECK(IPC2(SHMAT | 1 << 16, id, 0, &mem2, 0, 0) == -EINVAL_);
	CHECK(IPC2(SHMDT, 0, 0, 0, mem2, 0) == 0);
	CHECK(SC3(__NR_shmdt, mem, 0, 0) == 0);
	CHECK(SC3(__NR_shmdt, mem, 0, 0) == -EINVAL_);
	CHECK(IPC2(SHMCTL, id, IPC_RMID, 0, 0, 0) == 0);
	CHECK(IPC2(99, 0, 0, 0, 0, 0) == -ENOSYS_);
}

static void run_statfs(void)
{
	uint32_t s32[17];
	uint32_t s64[22];
	long fd = SC3(__NR_open, ".", 0, 0);

	s32[16] = s64[21] = GUARD;
	CHECK(SC3(__NR_statfs64, ".", 84, s64) == 0);
	CHECK(s64[21] == GUARD && s64[1] >= 512 && s64[2] > 0);
	/* f_namelen. */
	CHECK(s64[14] >= 14 && s64[14] <= 255);
	CHECK(SC3(__NR_statfs, ".", s32, 0) == 0);
	CHECK(s32[16] == GUARD && s32[0] == s64[0] && s32[1] == s64[1] &&
	      s32[2] == s64[2] && s32[9] == s64[14]);
	CHECK(SC3(__NR_fstatfs64, fd, 84, s64) == 0 && s64[2] == s32[2]);
	CHECK(SC3(__NR_fstatfs, fd, s32, 0) == 0 && s32[2] == s64[2]);
	CHECK(SC3(__NR_statfs64, ".", 88, s64) == -EINVAL_);
	CHECK(SC3(__NR_fstatfs64, fd, 0, s64) == -EINVAL_);
	CHECK(SC3(__NR_statfs64, ".", 84, BAD) == -EFAULT_);
	CHECK(SC3(__NR_statfs, BAD + 7, s32, 0) == -EFAULT_);
}

/* What a child gets that asks for the lock @cmd with @l. */
static int in_child(long fd, long nr, long cmd, void *l)
{
	int status = 0;
	long pid = SC3(__NR_fork, 0, 0, 0);

	if (pid == 0)
		quit((int)-SC3(nr, fd, cmd, l));
	CHECK(SC3(__NR_waitpid, pid, &status, 0) == pid);
	return status >> 8;
}

static void run_locks(void)
{
	/* Bytes from 4 GiB + 16 on, 8 of them. */
	struct flock64_32 high = { 1, 0, { 16, 1 }, { 8, 0 }, 0, GUARD };
	struct flock32 low = { 1, 0, 100, 10, 0, GUARD };
	struct flock32 ask = { 1, 0, 0, 0, 0, GUARD };
	struct flock64_32 ask64;
	long me = SC3(__NR_getpid, 0, 0, 0);
	long fd = SC3(__NR_open, LOCK_FILE, 0102, 0600);
	long pid;
	int status;

	CHECK(fd > 0);
	CHECK(SC3(__NR_fcntl, fd, 6, &low) == 0);
	CHECK(SC3(__NR_fcntl64, fd, 13, &high) == 0);
	CHECK(in_child(fd, __NR_fcntl64, 6, &low) == EAGAIN_);
	CHECK(in_child(fd, __NR_fcntl64, 13, &high) == EAGAIN_);
	/* The answer, in a child that says whether it was right. */
	pid = SC3(__NR_fork, 0, 0, 0);
	if (pid == 0)
	{
		CHECK(SC3(__NR_fcntl64, fd, 5, &ask) == 0);
		CHECK(ask.type == 1 && ask.start == 100 && ask.len == 10 &&
		      ask.pid == me && ask.guard == GUARD);
		ask64 = high;
		ask64.pid = 0;
		CHECK(SC3(__NR_fcntl64, fd, 12, &ask64) == 0);
		CHECK(ask64.start[0] == 16 && ask64.start[1] == 1 &&
		      ask64.len[0] == 8 && ask64.pid == me &&
		      ask64.guard == GUARD);
		/* From 200 on there is only the one past 4 GiB. */
		ask.type = 1;
		ask.start = 200;
		ask.len = 0;
		CHECK(SC3(__NR_fcntl64, fd, 5, &ask) == -EOVERFLOW_);
		quit(0);
	}
	CHECK(SC3(__NR_waitpid, pid, &status, 0) == pid && status == 0);
	/* The two calls are one. */
	CHECK(SC3(__NR_fcntl, fd, 13, &high) == 0);
	high.start[1] = 2;
	CHECK(SC3(__NR_fcntl64, fd, 37, &high) == 0);
	CHECK(SC3(__NR_fcntl64, fd, 6, BAD) == -EFAULT_);
	CHECK(SC3(__NR_fcntl64, fd, 12, BAD) == -EFAULT_);
	low.type = 77;
	CHECK(SC3(__NR_fcntl64, fd, 6, &low) == -EINVAL_);
	CHECK(SC3(__NR_unlink, LOCK_FILE, 0, 0) == 0);
}

static void run_limits(void)
{
	/* RLIMIT_CORE and RLIMIT_FSIZE, that nothing here meets. */
	uint32_t lim[3] = { 1000, 0xffffffffU, GUARD };
	uint32_t p64[4];
	uint32_t info[17];

	CHECK(SC3(__NR_ugetrlimit, 1, lim, 0) == 0 && lim[2] == GUARD);
	CHECK(lim[1] == 0xffffffffU);
	lim[0] = 0x90000000U;
	CHECK(SC3(__NR_setrlimit, 1, lim, 0) == 0);
	CHECK(SC(__NR_prlimit64, 0, 1, 0, p64, 0, 0) == 0);
	CHECK(p64[0] == 0x90000000U && p64[1] == 0 && p64[2] == 0xffffffffU &&
	      p64[3] == 0xffffffffU);
	/* 5 GiB is without a limit for the calls of 32 bits. */
	p64[0] = 0x40000000;
	p64[1] = 1;
	CHECK(SC(__NR_prlimit64, 0, 1, p64, 0, 0, 0) == 0);
	CHECK(SC3(__NR_ugetrlimit, 1, lim, 0) == 0 && lim[0] == 0xffffffffU);
	CHECK(SC3(__NR_getrlimit, 1, lim, 0) == 0 && lim[0] == 0x7fffffff &&
	      lim[1] == 0x7fffffff && lim[2] == GUARD);
	lim[0] = 2;
	lim[1] = 1;
	CHECK(SC3(__NR_setrlimit, 1, lim, 0) == -EINVAL_);
	CHECK(SC3(__NR_ugetrlimit, 99, lim, 0) == -EINVAL_);
	CHECK(SC3(__NR_ugetrlimit, 1, BAD + 4, 0) == -EFAULT_);
	CHECK(SC3(__NR_setrlimit, 1, BAD + 4, 0) == -EFAULT_);

	info[16] = GUARD;
	CHECK(SC3(__NR_sysinfo, info, 0, 0) == 0);
	CHECK(info[4] > 0 && info[5] <= info[4] && info[16] == GUARD);
	/* mem_unit; the memory is between 16 MiB and 4 TiB. */
	CHECK(info[13] >= 1 && (info[4] >> 10) * info[13] >= 16384);
	CHECK(SC3(__NR_sysinfo, BAD, 0, 0) == -EFAULT_);
}

static __attribute__((used, noreturn)) void start_c(uint32_t *sp)
{
	const char *what = sp[0] > 1 ? (const char *)sp[2] : "";

	if (same(what, "sem"))
		run_sem();
	else if (same(what, "msg"))
		run_msg();
	else if (same(what, "shm"))
		run_shm();
	else if (same(what, "statfs"))
		run_statfs();
	else if (same(what, "locks"))
		run_locks();
	else if (same(what, "limits"))
		run_limits();
	else
		fail(__FILE__, __LINE__);
	SC3(__NR_write, 1, "# ia32ipc ok\n", length("# ia32ipc ok\n"));
	quit(0);
}
