/* SPDX-License-Identifier: GPL-3.0-only */
/*
 * The calls of a static i386 program whose arguments are the same as in the
 * 64-bit ABI, or differ in a register only, for cases_x86_ia32.c.
 */

#include "ia32.h"
#include <asm/ldt.h>
#include <linux/audit.h>
#include <linux/filter.h>
#include <linux/ioctl.h>
#include <linux/openat2.h>
#include <linux/seccomp.h>

#define E2BIG_		7
#define EFAULT_		14
#define EXDEV_		18
#define EINVAL_		22
#define EOVERFLOW_	75
#define SIGUSR1_	10
#define GUARD		0x5a5a5a5aU
#define BAD		0xfffffff8U
#define FILE_NAME	"ia32misc.tmp"
#define AT_FDCWD_	(-100)

struct iov
{
	const void *base;
	uint32_t len;
};

struct cap_header
{
	uint32_t version;
	int32_t pid;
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

static void run_task(void)
{
	struct cap_header h = { 0x20080522, 0 };
	uint32_t caps[7];
	uint32_t mask[3] = { 0, 0, GUARD };
	uint32_t attr[14];
	uint32_t cpu = GUARD;
	uint32_t node = GUARD;
	int32_t param = 7;
	char name[17] = { 0 };

	caps[6] = GUARD;
	CHECK(SC3(__NR_capget, &h, caps, 0) == 0 && caps[6] == GUARD);
	CHECK(SC3(__NR_capset, &h, caps, 0) == 0);
	CHECK(SC(__NR_prctl, 15, "ia32name", 0, 0, 0, 0) == 0);
	CHECK(SC(__NR_prctl, 16, name, 0, 0, 0, 0) == 0);
	CHECK(same(name, "ia32name"));
	CHECK(SC3(__NR_personality, -1, 0, 0) >= 0);
	CHECK(SC3(__NR_sched_getscheduler, 0, 0, 0) == 0);
	CHECK(SC3(__NR_sched_getparam, 0, &param, 0) == 0 && param == 0);
	CHECK(SC3(__NR_sched_setparam, 0, &param, 0) == 0);
	CHECK(SC3(__NR_sched_setscheduler, 0, 0, &param) == 0);
	CHECK(SC3(__NR_sched_get_priority_max, 1, 0, 0) == 99);
	CHECK(SC3(__NR_sched_get_priority_min, 1, 0, 0) == 1);
	CHECK(SC(__NR_sched_getattr, 0, attr, sizeof(attr), 0, 0, 0) == 0);
	CHECK(attr[0] >= 48 && attr[1] == 0);
	CHECK(SC3(__NR_sched_setattr, 0, attr, 0) == 0);
	CHECK(SC3(__NR_sched_getaffinity, 0, 8, mask) > 0);
	CHECK((mask[0] | mask[1]) != 0 && mask[2] == GUARD);
	CHECK(SC3(__NR_sched_setaffinity, 0, 8, mask) == 0);
	mask[1] = GUARD;
	/* One word is enough where there are 32 CPUs or fewer. */
	CHECK(SC3(__NR_sched_getaffinity, 0, 4, mask) == 4);
	CHECK(mask[1] == GUARD);
	CHECK(SC3(__NR_sched_getaffinity, 0, 6, mask) == -EINVAL_);
	CHECK(SC3(__NR_sched_getaffinity, 0, 8, BAD + 4) == -EFAULT_);
	CHECK(SC3(__NR_getcpu, &cpu, &node, 0) == 0);
	CHECK(cpu < 1024 && node < 1024);
}

static void run_files(void)
{
	uint32_t info[128 / 4];
	uint32_t event[8];
	uint32_t mask[2] = { 1U << (SIGUSR1_ - 1), 0 };
	uint32_t count[2] = { 0, 0 };
	struct iov io = { "abc", 3 };
	char buf[8] = { 0 };
	struct iov in = { buf, 3 };
	int fds[2];
	long fd = SC3(__NR_open, FILE_NAME, 0102, 0600);
	long nfd;
	long sfd;

	CHECK(fd > 0);
	nfd = SC3(__NR_inotify_init1, 0, 0, 0);
	CHECK(nfd > 0);
	CHECK(SC3(__NR_inotify_add_watch, nfd, FILE_NAME, 2) == 1);
	/* The offset in two registers, then the flags. */
	CHECK(SC(__NR_pwritev2, fd, &io, 1, 5, 0, 0) == 3);
	CHECK(SC(__NR_preadv2, fd, &in, 1, 5, 0, 0) == 3);
	CHECK(buf[2] == 'c');
	CHECK(SC(__NR_preadv2, fd, &in, 1, 5, 1, 0) == 0);
	CHECK(SC3(__NR_read, nfd, event, sizeof(event)) == 16);
	CHECK(event[0] == 1 && event[1] == 2);
	CHECK(SC3(__NR_inotify_rm_watch, nfd, 1, 0) == 0);
	CHECK(SC(__NR_fadvise64, fd, 0, 0, 8, 0, 0) == 0);
	CHECK(SC(__NR_fadvise64, fd, 0, 0, 8, 99, 0) == -EINVAL_);

	CHECK(SC3(__NR_pipe, fds, 0, 0) == 0);
	CHECK(SC(__NR_vmsplice, fds[1], &io, 1, 0, 0, 0) == 3);
	CHECK(SC3(__NR_read, fds[0], buf, 8) == 3 && buf[0] == 'a');
	count[0] = 6;
	CHECK(SC(__NR_splice, fd, count, fds[1], 0, 8, 0) == 2);
	CHECK(count[0] == 8 && count[1] == 0);

	CHECK(SC(__NR_rt_sigprocmask, 0, mask, 0, 8, 0, 0) == 0);
	sfd = SC(__NR_signalfd4, -1, mask, 8, 0, 0, 0);
	CHECK(sfd > 0);
	CHECK(SC3(__NR_kill, SC3(__NR_getpid, 0, 0, 0), SIGUSR1_, 0) == 0);
	CHECK(SC3(__NR_read, sfd, info, 128) == 128 && info[0] == SIGUSR1_);
	CHECK(SC(__NR_signalfd4, -1, mask, 4, 0, 0, 0) == -EINVAL_);
	sfd = SC3(__NR_eventfd, 5, 0, 0);
	CHECK(sfd > 0 && SC3(__NR_read, sfd, count, 8) == 8);
	CHECK(count[0] == 5 && count[1] == 0);
	CHECK(SC3(__NR_pidfd_open, SC3(__NR_getpid, 0, 0, 0), 0, 0) > 0);
	/* sendfile(2) with an offset of 32 bits and one of 64. */
	count[0] = 6;
	count[1] = GUARD;
	CHECK(SC(__NR_sendfile, fds[1], fd, count, 9, 0, 0) == 2);
	CHECK(count[0] == 8 && count[1] == GUARD);
	count[0] = 6;
	count[1] = 0;
	CHECK(SC(__NR_sendfile64, fds[1], fd, count, 9, 0, 0) == 2);
	CHECK(count[0] == 8 && count[1] == 0);
	count[0] = 0x7fffffff;
	CHECK(SC(__NR_sendfile, fds[1], fd, count, 9, 0, 0) == -EOVERFLOW_);
	count[0] = 0x80000000U;
	CHECK(SC(__NR_sendfile, fds[1], fd, count, 9, 0, 0) == -EINVAL_);
	CHECK(SC(__NR_sendfile, fds[1], fd, BAD + 4, 9, 0, 0) == -EFAULT_);
	CHECK(SC3(__NR_unlink, FILE_NAME, 0, 0) == 0);
}

/* Its structure has 64-bit fields only: the same as in a 64-bit program. */
static void run_openat2(void)
{
	struct
	{
		struct open_how how;
		uint64_t more;
	} a = { { 0102, 0600, RESOLVE_BENEATH }, 0 };
	long fd = SC(__NR_openat2, AT_FDCWD_, FILE_NAME, &a, 24, 0, 0);

	CHECK(fd > 0);
	CHECK(SC(__NR_openat2, AT_FDCWD_, FILE_NAME, &a, 32, 0, 0) > 0);
	a.more = 1ULL << 32;
	CHECK(SC(__NR_openat2, AT_FDCWD_, FILE_NAME, &a, 32, 0, 0) == -E2BIG_);
	CHECK(SC(__NR_openat2, AT_FDCWD_, "../" FILE_NAME, &a, 24, 0, 0) == -EXDEV_);
	CHECK(SC(__NR_openat2, AT_FDCWD_, FILE_NAME, &a, 23, 0, 0) == -EINVAL_);
	CHECK(SC(__NR_openat2, AT_FDCWD_, FILE_NAME, &a, 0xffffffffU, 0, 0) == -E2BIG_);
	CHECK(SC(__NR_openat2, AT_FDCWD_, FILE_NAME, BAD, 24, 0, 0) == -EFAULT_);
	CHECK(SC(__NR_openat2, AT_FDCWD_, BAD, &a, 24, 0, 0) == -EFAULT_);
	a.how.flags = 1ULL << 33;
	CHECK(SC(__NR_openat2, AT_FDCWD_, FILE_NAME, &a, 24, 0, 0) == -EINVAL_);
	CHECK(SC3(__NR_unlink, FILE_NAME, 0, 0) == 0);
}

/* An entry of the LDT, the same structure as set_thread_area(2) has. */
static void run_ldt(void)
{
	static uint32_t word = 0x1234;
	struct user_desc d = { .entry_number = 3, .base_addr = (uint32_t)&word,
			       .limit = 3, .seg_32bit = 1, .useable = 1 };
	uint32_t got;

	CHECK(SC3(__NR_modify_ldt, 1, &d, sizeof(d)) == 0);
	__asm__ volatile("mov %w1, %%fs\n"
			 "movl %%fs:0, %0" : "=r"(got) : "r"(3 << 3 | 7));
	CHECK(got == 0x1234);
	CHECK(SC3(__NR_modify_ldt, 1, &d, 8) == -EINVAL_);
	CHECK(SC3(__NR_modify_ldt, 1, BAD, sizeof(d)) == -EFAULT_);
}

#define LOAD(at) BPF_STMT(BPF_LD | BPF_W | BPF_ABS, (at))
#define UNLESS(k, n) BPF_JUMP(BPF_JMP | BPF_JEQ | BPF_K, (k), 0, (n))
#define RETURN(k) BPF_STMT(BPF_RET | BPF_K, (k))

/*
 * seccomp(2) with the struct sock_fprog of i386: a length and a pointer of 4
 * bytes. The filter sees the numbers of i386, and arguments of 32 bits.
 */
static void run_seccomp(void)
{
	static struct sock_filter filter[] = {
		LOAD(4), UNLESS(AUDIT_ARCH_I386, 9),
		LOAD(0), UNLESS(__NR_getppid, 7),
		LOAD(16), UNLESS(0xffffff00U, 5),
		LOAD(20), UNLESS(0, 3),
		LOAD(12), UNLESS(0, 1),
		RETURN(SECCOMP_RET_ERRNO | 77),
		RETURN(SECCOMP_RET_ALLOW),
	};
	struct
	{
		struct sock_fprog prog;
		uint32_t guard;
	} f = { { 12, filter }, BAD };
	long pid;
	int status = 0;

	CHECK(sizeof(f.prog) == 8);
	CHECK(SC(__NR_prctl, 38, 1, 0, 0, 0, 0) == 0);
	CHECK(SC3(__NR_seccomp, 1, 0, BAD + 4) == -EFAULT_);
	CHECK(SC(__NR_prctl, 22, 2, BAD, 0, 0, 0) == -EFAULT_);
	CHECK(SC3(__NR_seccomp, 1, 0, &f) == 0);
	CHECK(SC3(__NR_getppid, 0xffffff00U, 0, 0) == -77);
	CHECK(SC3(__NR_getppid, 0, 0, 0) > 0);
	CHECK(SC(__NR_prctl, 22, 2, &f.prog, 0, 0, 0) == 0);

	pid = SC3(__NR_fork, 0, 0, 0);
	if (pid == 0)
	{
		CHECK(SC3(__NR_getppid, 0xffffff00U, 0, 0) == -77);
		quit(9);
	}
	CHECK(SC3(__NR_waitpid, pid, &status, 0) == pid && status == 9 << 8);
}

/* The listener of a filter: its structures are those of 64 bits. */
static void run_listener(void)
{
	static struct sock_filter filter[] = {
		LOAD(0), UNLESS(__NR_getppid, 1),
		RETURN(SECCOMP_RET_USER_NOTIF),
		RETURN(SECCOMP_RET_ALLOW),
	};
	struct sock_fprog prog = { 4, filter };
	struct seccomp_notif_resp resp = { 0 };
	struct seccomp_notif_addfd add = { 0 };
	struct seccomp_notif n = { 0 };
	int status = 0;
	long pid;
	long fd;

	CHECK(SC(__NR_prctl, 38, 1, 0, 0, 0, 0) == 0);
	fd = SC3(__NR_seccomp, 1, SECCOMP_FILTER_FLAG_NEW_LISTENER, &prog);
	CHECK(fd >= 0);
	pid = SC3(__NR_fork, 0, 0, 0);
	if (pid == 0)
		quit(SC3(__NR_getppid, 0xffffff00U, 0, 0) == -7 ? 9 : 1);
	CHECK(SC3(__NR_ioctl, fd, SECCOMP_IOCTL_NOTIF_RECV, BAD) == -EFAULT_);
	CHECK(SC3(__NR_ioctl, fd, SECCOMP_IOCTL_NOTIF_RECV, &n) == 0);
	CHECK(n.pid == (uint32_t)pid && n.data.nr == __NR_getppid);
	CHECK(n.data.arch == AUDIT_ARCH_I386);
	CHECK(n.data.args[0] == 0xffffff00U);
	CHECK(SC3(__NR_ioctl, fd, SECCOMP_IOCTL_NOTIF_ID_VALID, &n.id) == 0);
	add.id = n.id;
	add.srcfd = 1000;
	CHECK(SC3(__NR_ioctl, fd, SECCOMP_IOCTL_NOTIF_ADDFD, &add) == -9);
	resp.id = n.id;
	resp.error = -7;
	CHECK(SC3(__NR_ioctl, fd, SECCOMP_IOCTL_NOTIF_SEND, &resp) == 0);
	CHECK(SC3(__NR_waitpid, pid, &status, 0) == pid && status == 9 << 8);
}

/* Strict mode has the four calls of i386, not the numbers of x86-64. */
static void run_strict(void)
{
	long pid = SC3(__NR_fork, 0, 0, 0);
	int status = 0;

	if (pid == 0)
	{
		CHECK(SC(__NR_prctl, 22, 1, 0, 0, 0, 0) == 0);
		CHECK(SC3(__NR_write, 1, "# strict\n", 9) == 9);
		SC3(__NR_exit, 5, 0, 0);
	}
	CHECK(SC3(__NR_waitpid, pid, &status, 0) == pid && status == 5 << 8);
	pid = SC3(__NR_fork, 0, 0, 0);
	if (pid == 0)
	{
		CHECK(SC(__NR_prctl, 22, 1, 0, 0, 0, 0) == 0);
		/* exit(2) of x86-64, umask(2) here. */
		SC3(60, 5, 0, 0);
		SC3(__NR_exit, 6, 0, 0);
	}
	CHECK(SC3(__NR_waitpid, pid, &status, 0) == pid && status == 9);
}

static __attribute__((used, noreturn)) void start_c(uint32_t *sp)
{
	const char *what = sp[0] > 1 ? (const char *)sp[2] : "";

	if (same(what, "task"))
		run_task();
	else if (same(what, "files"))
		run_files();
	else if (same(what, "openat2"))
		run_openat2();
	else if (same(what, "ldt"))
		run_ldt();
	else if (same(what, "seccomp"))
		run_seccomp();
	else if (same(what, "listener"))
		run_listener();
	else if (same(what, "strict"))
		run_strict();
	else
		fail(__FILE__, __LINE__);
	SC3(__NR_write, 1, "# ia32misc ok\n", length("# ia32misc ok\n"));
	quit(0);
}
