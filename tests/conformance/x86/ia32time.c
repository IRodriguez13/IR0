/* SPDX-License-Identifier: GPL-3.0-only */
/*
 * The system calls with a time of a static i386 program, for
 * cases_x86_ia32.c: argv[1] says which part to run. Each structure is
 * written out here: two ABIs of the same call differ only in it.
 */

#include "ia32.h"

#define ECHILD_		10
#define EAGAIN_		11
#define EFAULT_		14
#define EINVAL_		22
#define ETIMEDOUT_	110

#define REALTIME	0
#define MONOTONIC	1
#define ABSTIME		1
#define SIGUSR1_	10
#define SIGCONT_	18
#define SIGSTOP_	19
#define EINTR_		4
#define SIGALRM_	14
#define MS		1000000
#define GUARD		0x5a5a5a5aU
/* The last word a pointer can name, and none of it is the program's. */
#define BAD		0xfffffff8U
#define AT_FDCWD_	(-100)

struct time32
{
	int32_t sec;
	int32_t nsec;
};

/* struct __kernel_timespec: the last word is no part of tv_nsec. */
struct time64
{
	int64_t sec;
	int32_t nsec;
	uint32_t pad;
};

struct itimer32
{
	struct time32 interval;
	struct time32 value;
};

struct itimer64
{
	struct time64 interval;
	struct time64 value;
};

struct argpack
{
	const uint32_t *mask;
	uint32_t size;
};

struct pollfd32
{
	int32_t fd;
	int16_t events;
	int16_t revents;
};

struct epoll32
{
	uint32_t events;
	uint32_t data[2];
} __attribute__((packed));

struct sigevent32
{
	uint32_t value;
	int32_t signo;
	int32_t notify;
	int32_t pad[13];
};

struct sembuf32
{
	uint16_t num;
	int16_t op;
	int16_t flg;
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

static const uint32_t usr1_mask[2] = { 1U << (SIGUSR1_ - 1), 0 };

static int64_t now_ns(int clock)
{
	struct time64 ts = { 0, 0, GUARD };

	CHECK(SC3(__NR_clock_gettime64, clock, &ts, 0) == 0);
	/* All 16 bytes are written. */
	CHECK(ts.pad == 0);
	return ts.sec * 1000000000LL + ts.nsec;
}

static int near(int64_t a, int64_t b)
{
	int64_t d = a - b;

	return d > -2000000000LL && d < 2000000000LL;
}

static void run_clocks(void)
{
	struct time32 t32[2] = { { 0, 0 }, { GUARD, GUARD } };
	struct time64 t64 = { 0, 0, GUARD };
	uint32_t word[2] = { 0, GUARD };
	uint32_t ticks[5] = { GUARD, GUARD, GUARD, GUARD, GUARD };
	int64_t real = now_ns(REALTIME);

	CHECK(SC3(__NR_clock_gettime, REALTIME, t32, 0) == 0);
	CHECK(near(real, t32[0].sec * 1000000000LL + t32[0].nsec));
	CHECK((uint32_t)t32[1].sec == GUARD);
	CHECK(SC3(__NR_clock_getres, MONOTONIC, t32, 0) == 0);
	CHECK(t32[0].sec == 0 && t32[0].nsec > 0 &&
	      (uint32_t)t32[1].sec == GUARD);
	CHECK(SC3(__NR_clock_getres_time64, MONOTONIC, &t64, 0) == 0);
	CHECK(t64.sec == 0 && t64.nsec == t32[0].nsec);
	CHECK(SC3(__NR_clock_getres, MONOTONIC, 0, 0) == 0);
	CHECK(SC3(__NR_gettimeofday, t32, 0, 0) == 0);
	CHECK(near(real, t32[0].sec * 1000000000LL + t32[0].nsec * 1000LL));
	CHECK((uint32_t)t32[1].sec == GUARD && t32[0].nsec < 1000000);
	CHECK(near(real, SC3(__NR_time, word, 0, 0) * 1000000000LL));
	CHECK(word[0] != 0 && word[1] == GUARD);
	(void)SC3(__NR_times, ticks, 0, 0);
	CHECK(ticks[0] < 1000 && ticks[3] == 0 && ticks[4] == GUARD);

	/* None of these sets the clock. */
	t32[0].sec = 1;
	t32[0].nsec = -1;
	CHECK(SC3(__NR_clock_settime, REALTIME, t32, 0) == -EINVAL_);
	CHECK(SC3(__NR_settimeofday, t32, 0, 0) == -EINVAL_);
	t64.sec = 1;
	t64.nsec = 1000000000;
	CHECK(SC3(__NR_clock_settime64, REALTIME, &t64, 0) == -EINVAL_);
	CHECK(near(real, now_ns(REALTIME)));

	CHECK(SC3(__NR_clock_gettime, REALTIME, BAD + 4, 0) == -EFAULT_);
	CHECK(SC3(__NR_clock_gettime64, REALTIME, BAD, 0) == -EFAULT_);
	CHECK(SC3(__NR_clock_getres_time64, REALTIME, BAD, 0) == -EFAULT_);
	CHECK(SC3(__NR_gettimeofday, BAD + 4, 0, 0) == -EFAULT_);
	CHECK(SC3(__NR_time, BAD + 7, 0, 0) == -EFAULT_);
	CHECK(SC3(__NR_times, BAD, 0, 0) == -EFAULT_);
}

static void run_sleep(void)
{
	struct time32 t32 = { 0, 20 * MS };
	struct time64 t64 = { 0, 20 * MS, GUARD };
	struct time32 rem = { GUARD, GUARD };
	int64_t start = now_ns(MONOTONIC);

	CHECK(SC3(__NR_nanosleep, &t32, &rem, 0) == 0);
	CHECK(now_ns(MONOTONIC) - start >= 20 * MS);
	CHECK((uint32_t)rem.sec == GUARD);
	start = now_ns(MONOTONIC);
	CHECK(SC(__NR_clock_nanosleep, MONOTONIC, 0, &t32, 0, 0, 0) == 0);
	CHECK(SC(__NR_clock_nanosleep_time64, MONOTONIC, 0, &t64, 0, 0, 0) ==
	      0);
	CHECK(now_ns(MONOTONIC) - start >= 40 * MS);
	CHECK(SC3(__NR_clock_gettime64, MONOTONIC, &t64, 0) == 0);
	t64.nsec += 20 * MS;
	t64.sec += t64.nsec >= 1000000000;
	t64.nsec -= t64.nsec >= 1000000000 ? 1000000000 : 0;
	start = t64.sec * 1000000000LL + t64.nsec;
	CHECK(SC(__NR_clock_nanosleep_time64, MONOTONIC, ABSTIME, &t64, 0, 0,
		 0) == 0);
	CHECK(now_ns(MONOTONIC) >= start);

	t32.nsec = -1;
	CHECK(SC3(__NR_nanosleep, &t32, 0, 0) == -EINVAL_);
	t32.sec = -1;
	t32.nsec = 0;
	CHECK(SC3(__NR_nanosleep, &t32, 0, 0) == -EINVAL_);
	t64.sec = 0;
	t64.nsec = -1;
	CHECK(SC(__NR_clock_nanosleep_time64, MONOTONIC, 0, &t64, 0, 0, 0) ==
	      -EINVAL_);
	CHECK(SC3(__NR_nanosleep, BAD + 4, 0, 0) == -EFAULT_);
	CHECK(SC3(__NR_nanosleep, 0, 0, 0) == -EFAULT_);
}

/*
 * Two stops in one sleep: the second one is in restart_syscall(2), 0 in this
 * ABI, and still writes the 8 bytes of the call that began it.
 */
static void run_sleep_stopped(void)
{
	struct time32 t32 = { 0, 200 * MS };
	struct time32 nap = { 0, 40 * MS };
	uint32_t rem[4] = { GUARD, GUARD, GUARD, GUARD };
	const int64_t start = now_ns(MONOTONIC);
	const long self = SC3(__NR_getpid, 0, 0, 0);
	uint32_t status = GUARD;
	long pid = SC3(__NR_fork, 0, 0, 0);
	int i;

	if (pid == 0)
	{
		for (i = 0; i < 4; i++)
		{
			SC3(__NR_nanosleep, &nap, 0, 0);
			SC3(__NR_kill, self, i % 2 ? SIGCONT_ : SIGSTOP_, 0);
		}
		SC3(__NR_exit, 0, 0, 0);
	}
	CHECK(pid > 0);
	CHECK(SC3(__NR_nanosleep, &t32, rem, 0) == 0);
	CHECK(now_ns(MONOTONIC) - start >= 200 * MS);
	CHECK(rem[0] == 0 && rem[1] < 200 * MS);
	CHECK(rem[2] == GUARD && rem[3] == GUARD);
	CHECK(SC3(__NR_waitpid, pid, &status, 0) == pid && status == 0);
	CHECK(SC3(__NR_restart_syscall, 0, 0, 0) == -EINTR_);
}

static void run_timers(void)
{
	static const uint32_t alrm_usr1[2] = {
		1U << (SIGALRM_ - 1) | 1U << (SIGUSR1_ - 1), 0
	};
	struct itimer32 it = { { 0, 0 }, { 0, 20000 } };	/* timeval */
	struct itimer32 old[2] = { { { 1, 1 }, { 1, 1 } },
				   { { GUARD, GUARD }, { 0, 0 } } };
	struct itimer64 it64 = { { 0, 0, GUARD }, { 100, 5, GUARD } };
	struct itimer64 got;
	struct time32 wait = { 5, 0 };
	struct time64 wait64 = { 5, 0, GUARD };
	struct sigevent32 ev = { 0xfedcba98U, SIGUSR1_, 0, { 0 } };
	uint32_t info[33];
	uint32_t ticks[3];
	int timer;
	long fd;

	info[32] = GUARD;
	CHECK(SC(__NR_rt_sigprocmask, 0, alrm_usr1, 0, 8, 0, 0) == 0);
	CHECK(SC3(__NR_setitimer, 0, &it, old) == 0);
	CHECK(old[0].value.sec == 0 && old[0].interval.nsec == 0);
	CHECK((uint32_t)old[1].interval.sec == GUARD);
	CHECK(SC3(__NR_getitimer, 0, old, 0) == 0);
	CHECK(old[0].value.sec == 0 && old[0].value.nsec <= 20000);
	CHECK(SC(__NR_rt_sigtimedwait, alrm_usr1, info, &wait, 8, 0, 0) ==
	      SIGALRM_);
	CHECK(info[0] == SIGALRM_ && info[32] == GUARD);
	it.value.nsec = 1000000;
	CHECK(SC3(__NR_setitimer, 0, &it, 0) == -EINVAL_);

	CHECK(SC3(__NR_timer_create, MONOTONIC, &ev, &timer) == 0);
	CHECK(SC(__NR_timer_settime64, timer, 0, &it64, 0, 0, 0) == 0);
	CHECK(SC3(__NR_timer_gettime, timer, old, 0) == 0);
	CHECK(old[0].value.sec == 99 && old[0].interval.sec == 0);
	it.value.sec = 0;
	it.value.nsec = 10 * MS;
	CHECK(SC(__NR_timer_settime, timer, 0, &it, old, 0, 0) == 0);
	CHECK(old[0].value.sec == 99 && (uint32_t)old[1].interval.sec == GUARD);
	CHECK(SC(__NR_rt_sigtimedwait_time64, alrm_usr1, info, &wait64, 8, 0,
		 0) == SIGUSR1_);
	/* SI_TIMER, the timer, its overrun and the value it was given. */
	CHECK(info[2] == (uint32_t)-2 && info[3] == (uint32_t)timer);
	CHECK(info[5] == 0xfedcba98U && info[32] == GUARD);
	CHECK(SC3(__NR_timer_gettime64, timer, &got, 0) == 0);
	CHECK(got.value.sec == 0 && got.value.nsec == 0);
	CHECK(SC3(__NR_timer_getoverrun, timer, 0, 0) == 0);
	CHECK(SC(__NR_timer_settime, timer, 0, BAD, 0, 0, 0) == -EFAULT_);
	CHECK(SC3(__NR_timer_delete, timer, 0, 0) == 0);
	CHECK(SC3(__NR_timer_create, MONOTONIC, BAD, &timer) == -EFAULT_);
	wait.sec = 0;
	wait.nsec = MS;
	CHECK(SC(__NR_rt_sigtimedwait, alrm_usr1, 0, &wait, 8, 0, 0) ==
	      -EAGAIN_);
	wait.nsec = -1;
	CHECK(SC(__NR_rt_sigtimedwait, alrm_usr1, 0, &wait, 8, 0, 0) ==
	      -EINVAL_);

	fd = SC3(__NR_timerfd_create, MONOTONIC, 0, 0);
	CHECK(fd > 0);
	CHECK(SC(__NR_timerfd_settime64, fd, 0, &it64, 0, 0, 0) == 0);
	CHECK(SC3(__NR_timerfd_gettime, fd, old, 0) == 0);
	CHECK(old[0].value.sec == 99 && (uint32_t)old[1].interval.sec == GUARD);
	CHECK(SC(__NR_timerfd_settime, fd, 0, &it, &old, 0, 0) == 0);
	CHECK(old[0].value.sec == 99);
	CHECK(SC3(__NR_read, fd, ticks, 8) == 8 && ticks[0] == 1);
	CHECK(SC3(__NR_timerfd_gettime64, fd, &got, 0) == 0);
	CHECK(got.value.sec == 0 && got.value.nsec == 0);
	CHECK(SC(__NR_timerfd_settime64, fd, 0, BAD, 0, 0, 0) == -EFAULT_);
}

static void run_poll(void)
{
	const struct argpack pack = { usr1_mask, 8 };
	const struct argpack short_pack = { usr1_mask, 4 };
	const struct argpack bad_pack = { (const uint32_t *)BAD, 8 };
	struct epoll32 ev[2] = { { 1, { 0x11111111, 0xfedcba98U } },
				 { GUARD, { GUARD, GUARD } } };
	struct time32 t32 = { 0, 20 * MS };
	struct time64 t64 = { 0, 20 * MS, GUARD };
	struct pollfd32 pfd;
	int64_t start = now_ns(MONOTONIC);
	uint32_t *set;
	int fd[2];
	char *map;
	long ep;

	CHECK(SC3(__NR_pipe, fd, 0, 0) == 0 && fd[1] < 32);
	pfd.fd = fd[0];
	pfd.events = 1;
	CHECK(SC(__NR_ppoll, &pfd, 1, &t32, usr1_mask, 8, 0) == 0);
	CHECK(SC(__NR_ppoll_time64, &pfd, 1, &t64, usr1_mask, 8, 0) == 0);
	/* A set of one word, at the end of what is mapped. */
	map = (char *)SC(__NR_mmap2, 0, 8192, 3, 0x22, -1, 0);
	CHECK((uint32_t)map < 0xffffe000U);
	CHECK(SC3(__NR_munmap, map + 4096, 4096, 0) == 0);
	set = (uint32_t *)(map + 4092);
	*set = 1U << fd[0];
	t32.sec = 0;
	t32.nsec = 20 * MS;
	CHECK(SC(__NR_pselect6, fd[0] + 1, set, 0, 0, &t32, &pack) == 0);
	CHECK(*set == 0 && t32.sec == 0 && t32.nsec == 0);
	*set = 1U << fd[0];
	t64.sec = 0;
	t64.nsec = 20 * MS;
	t64.pad = GUARD;
	CHECK(SC(__NR_pselect6_time64, fd[0] + 1, set, 0, 0, &t64, &pack) ==
	      0);
	CHECK(*set == 0 && t64.sec == 0 && t64.nsec == 0);
	*set = 1U << fd[0];
	t32.nsec = 20000;
	CHECK(SC(__NR__newselect, fd[0] + 1, set, 0, 0, &t32, 0) == 0);
	CHECK(now_ns(MONOTONIC) - start >= 100 * MS);

	CHECK(SC3(__NR_write, fd[1], "x", 1) == 1);
	set = (uint32_t *)map;
	set[0] = 1U << fd[0];
	set[1] = GUARD;
	CHECK(SC(__NR__newselect, 32, set, 0, 0, 0, 0) == 1);
	CHECK(set[0] == 1U << fd[0] && set[1] == GUARD);
	CHECK(SC(__NR_pselect6, 32, set, 0, 0, 0, &short_pack) == -EINVAL_);
	CHECK(SC(__NR_pselect6, 32, set, 0, 0, 0, &bad_pack) == -EFAULT_);
	CHECK(SC(__NR_pselect6, 32, set, 0, 0, 0, BAD + 4) == -EFAULT_);
	CHECK(SC(__NR_pselect6, 32, BAD + 6, 0, 0, 0, 0) == -EFAULT_);
	t64.nsec = -1;
	CHECK(SC(__NR_pselect6_time64, 32, set, 0, 0, &t64, 0) == -EINVAL_);
	CHECK(SC(__NR_ppoll_time64, &pfd, 1, &t64, 0, 0, 0) == -EINVAL_);
	CHECK(SC(__NR_ppoll_time64, &pfd, 1, BAD, 0, 0, 0) == -EFAULT_);

	ep = SC3(__NR_epoll_create, 1, 0, 0);
	CHECK(ep > 0);
	CHECK(SC(__NR_epoll_ctl, ep, 1, fd[0], ev, 0, 0) == 0);
	ev[0].data[1] = 0;
	CHECK(SC(__NR_epoll_wait, ep, ev, 1, 1000, 0, 0) == 1);
	CHECK(ev[0].events == 1 && ev[0].data[0] == 0x11111111 &&
	      ev[0].data[1] == 0xfedcba98U && ev[1].events == GUARD);
	CHECK(SC(__NR_epoll_pwait, ep, ev, 1, 1000, usr1_mask, 8) == 1);
}

static void run_usage(void)
{
	/* 18 words. */
	uint32_t ru[19];
	uint32_t info[33];
	int status = 0;
	long pid;

	ru[18] = GUARD;
	CHECK(SC3(__NR_getrusage, 0, ru, 0) == 0);
	CHECK(ru[0] < 100 && ru[1] < 1000000);
	CHECK(ru[18] == GUARD);
	CHECK(SC3(__NR_getrusage, 5, ru, 0) == -EINVAL_);
	CHECK(SC3(__NR_getrusage, 0, BAD, 0) == -EFAULT_);
	pid = SC3(__NR_fork, 0, 0, 0);
	if (pid == 0)
		quit(3);
	CHECK(SC(__NR_wait4, pid, &status, 0, ru, 0, 0) == pid);
	CHECK(status == 3 << 8 && ru[1] < 1000000 && ru[18] == GUARD);
	pid = SC3(__NR_fork, 0, 0, 0);
	if (pid == 0)
		quit(4);
	info[32] = GUARD;
	CHECK(SC(__NR_waitid, 1, pid, info, 4, ru, 0) == 0);
	CHECK(info[0] == 17 && info[2] == 1 && info[3] == (uint32_t)pid &&
	      info[5] == 4);
	CHECK(info[32] == GUARD && ru[18] == GUARD);
	CHECK(SC(__NR_wait4, -1, 0, 0, 0, 0, 0) == -ECHILD_);
}

static void run_utimes(void)
{
	static const char name[] = "ia32time.tmp";
	struct time32 t32[2] = { { 1000000001, 5 * MS }, { 1000000002, 0 } };
	struct time64 t64[2] = { { 0x80000001LL, 0, GUARD },
				 { 0, 0x3ffffffe, GUARD } };	/* OMIT */
	uint32_t stx[64];
	long fd = SC3(__NR_open, name, 0102, 0600);

	/* struct statx: stx_atime at 64 and stx_mtime at 112. */
	CHECK(fd > 0);
	CHECK(SC(__NR_utimensat, AT_FDCWD_, name, t32, 0, 0, 0) == 0);
	CHECK(SC(__NR_statx, AT_FDCWD_, name, 0, 0x7ff, stx, 0) == 0);
	CHECK(stx[16] == 1000000001 && stx[28] == 1000000002);
	CHECK(SC(__NR_utimensat_time64, fd, 0, t64, 0, 0, 0) == 0);
	CHECK(SC(__NR_statx, AT_FDCWD_, name, 0, 0x7ff, stx, 0) == 0);
	CHECK(stx[16] == 0x80000001U && stx[17] == 0 && stx[28] == 1000000002);
	t32[1].nsec = -5;
	CHECK(SC(__NR_utimensat, AT_FDCWD_, name, t32, 0, 0, 0) == -EINVAL_);
	CHECK(SC(__NR_utimensat_time64, AT_FDCWD_, name, BAD - 16, 0, 0, 0) ==
	      -EFAULT_);
	CHECK(SC3(__NR_unlink, name, 0, 0) == 0);
}

/* The queues and semaphores with a time. */
static void run_ipc(void)
{
	static const char name[] = "ia32time";
	int32_t attr[9] = { 0, 3, 16, 0, 0, 0, 0, 0, (int32_t)GUARD };
	struct sembuf32 down = { 0, -1, 0 };
	struct time32 t32 = { 1, 0 };
	struct time64 t64 = { 1, 0, GUARD };
	struct sigevent32 ev = { 0x89abcdefU, SIGUSR1_, 0, { 0 } };
	uint32_t info[32];
	uint32_t prio = 0;
	char buf[16];
	long mq;
	long sem;

	mq = SC(__NR_mq_open, name, 0102, 0600, attr, 0, 0);
	CHECK(mq > 0);
	CHECK(SC3(__NR_mq_unlink, name, 0, 0) == 0);
	attr[1] = 0;
	CHECK(SC3(__NR_mq_getsetattr, mq, 0, attr) == 0);
	CHECK(attr[1] == 3 && attr[2] == 16 && attr[8] == (int32_t)GUARD);
	/* Both times passed long ago. */
	CHECK(SC(__NR_mq_timedreceive, mq, buf, 16, &prio, &t32, 0) ==
	      -ETIMEDOUT_);
	CHECK(SC(__NR_mq_timedreceive_time64, mq, buf, 16, &prio, &t64, 0) ==
	      -ETIMEDOUT_);
	CHECK(SC(__NR_rt_sigprocmask, 0, usr1_mask, 0, 8, 0, 0) == 0);
	CHECK(SC3(__NR_mq_notify, mq, &ev, 0) == 0);
	CHECK(SC(__NR_mq_timedsend, mq, "a", 1, 7, &t32, 0) == 0);
	CHECK(SC(__NR_rt_sigtimedwait, usr1_mask, info, 0, 8, 0, 0) ==
	      SIGUSR1_);
	CHECK(info[2] == (uint32_t)-3 && info[5] == 0x89abcdefU);
	CHECK(SC(__NR_mq_timedsend_time64, mq, "b", 1, 9, &t64, 0) == 0);
	CHECK(SC(__NR_mq_timedreceive, mq, buf, 16, &prio, 0, 0) == 1);
	CHECK(buf[0] == 'b' && prio == 9);
	t32.nsec = -1;
	CHECK(SC(__NR_mq_timedreceive, mq, buf, 16, &prio, &t32, 0) ==
	      -EINVAL_);

	sem = SC3(__NR_semget, 0, 1, 0600);
	CHECK(sem >= 0);
	t64.sec = 0;
	t64.nsec = 10 * MS;
	CHECK(SC(__NR_semtimedop_time64, sem, &down, 1, &t64, 0, 0) ==
	      -EAGAIN_);
	t64.nsec = -1;
	CHECK(SC(__NR_semtimedop_time64, sem, &down, 1, &t64, 0, 0) ==
	      -EINVAL_);
	CHECK(SC(__NR_semtimedop_time64, sem, &down, 1, BAD, 0, 0) ==
	      -EFAULT_);
	CHECK(SC(__NR_semctl, sem, 0, 0, 0, 0, 0) == 0);

	CHECK(SC3(__NR_sched_rr_get_interval, 0, &t32, 0) == 0);
	CHECK(SC3(__NR_sched_rr_get_interval_time64, 0, &t64, 0) == 0);
	CHECK(t32.sec == t64.sec && t32.nsec / MS == t64.nsec / MS);
}

static __attribute__((used, noreturn)) void start_c(uint32_t *sp)
{
	const char *what = sp[0] > 1 ? (const char *)sp[2] : "";

	if (same(what, "clocks"))
		run_clocks();
	else if (same(what, "sleep"))
		run_sleep();
	else if (same(what, "stopped"))
		run_sleep_stopped();
	else if (same(what, "timers"))
		run_timers();
	else if (same(what, "poll"))
		run_poll();
	else if (same(what, "usage"))
		run_usage();
	else if (same(what, "utimes"))
		run_utimes();
	else if (same(what, "ipc"))
		run_ipc();
	else
		fail(__FILE__, __LINE__);
	SC3(__NR_write, 1, "# ia32time ok\n", length("# ia32time ok\n"));
	quit(0);
}
