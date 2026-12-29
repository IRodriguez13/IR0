/* SPDX-License-Identifier: GPL-3.0-only */
/*
 * Threads of a static i386 program, for cases_x86_ia32.c: argv[1] says which
 * part to run.
 */

#include <asm/ldt.h>
#include <linux/futex.h>
#include <linux/sched.h>
#include "ia32.h"

#define EAGAIN_		11
#define EFAULT_		14
#define EINVAL_		22
#define ETIMEDOUT_	110

#define THREAD_FLAGS                                                         \
	(CLONE_VM | CLONE_FS | CLONE_FILES | CLONE_SIGHAND | CLONE_THREAD |  \
	 CLONE_SYSVSEM | CLONE_SETTLS | CLONE_PARENT_SETTID |                \
	 CLONE_CHILD_CLEARTID)
#define STACK_BYTES	16384
#define TLS_MAIN	0x11111111U
#define TLS_THREAD	0x22222222U
#define PAUSE_NS	20000000U

struct robust_head
{
	void *next;
	int32_t futex_offset;
	void *pending;
};

/* A lock between its number and the entry of the list. */
struct robust_lock
{
	uint32_t futex;
	void *next;
};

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
	int32_t pad;
};

long do_clone(uint32_t flags, void *stack, uint32_t *ptid,
	      struct user_desc *tls, uint32_t *ctid);
long do_clone3(struct clone_args *args, uint32_t size);
void thread_main(void);

__asm__(".text\n"
	".globl _start\n"
	"_start:\n"
	"	mov %esp, %eax\n"
	"	and $-16, %esp\n"
	"	sub $12, %esp\n"
	"	push %eax\n"
	"	call start_c\n"
	"	hlt\n"
	"do_clone:\n"
	"	push %ebx\n"
	"	push %esi\n"
	"	push %edi\n"
	"	mov $120, %eax\n"
	"	mov 16(%esp), %ebx\n"
	"	mov 20(%esp), %ecx\n"
	"	mov 24(%esp), %edx\n"
	"	mov 28(%esp), %esi\n"
	"	mov 32(%esp), %edi\n"
	"	int $0x80\n"
	"	test %eax, %eax\n"
	"	jz thread_main\n"
	"	pop %edi\n"
	"	pop %esi\n"
	"	pop %ebx\n"
	"	ret\n"
	"do_clone3:\n"
	"	push %ebx\n"
	"	mov $435, %eax\n"
	"	mov 8(%esp), %ebx\n"
	"	mov 12(%esp), %ecx\n"
	"	int $0x80\n"
	"	test %eax, %eax\n"
	"	jz thread_main\n"
	"	pop %ebx\n"
	"	ret\n");

static uint8_t stack[STACK_BYTES] __attribute__((aligned(16)));
static uint32_t tls_main[4];
static uint32_t tls_thread[4];
static uint32_t tid;
static volatile uint32_t gate;
static volatile uint32_t thread_saw;

static uint32_t gs_read(void)
{
	uint32_t v;

	__asm__ volatile("movl %%gs:0, %0" : "=r"(v));
	return v;
}

static void gs_write(uint32_t v)
{
	__asm__ volatile("movl %0, %%gs:4" : : "r"(v));
}

__attribute__((noreturn)) void thread_main(void)
{
	thread_saw = gs_read();
	gs_write(7);
	SC(__NR_futex, &gate, FUTEX_WAIT, 0, 0, 0, 0);
	thread_saw += gs_read();
	for (;;)
		SC3(__NR_exit, 0, 0, 0);
}

static struct user_desc tls_desc(uint32_t entry, void *base)
{
	struct user_desc d = { .entry_number = entry,
			       .base_addr = (uint32_t)base,
			       .limit = 0xfffff, .seg_32bit = 1,
			       .limit_in_pages = 1, .useable = 1 };

	return d;
}

static uint32_t main_tls(void)
{
	struct user_desc d = tls_desc((uint32_t)-1, tls_main);

	tls_main[0] = TLS_MAIN;
	CHECK(SC3(__NR_set_thread_area, &d, 0, 0) == 0);
	__asm__ volatile("mov %w0, %%gs" : : "r"(d.entry_number << 3 | 3));
	CHECK(gs_read() == TLS_MAIN);
	return d.entry_number;
}

/* Until the thread is gone and its TID word says so. */
static void join(long id)
{
	long now;

	CHECK(id > 0);
	while ((now = (long)*(volatile uint32_t *)&tid) != 0)
	{
		CHECK(now == id);
		SC(__NR_futex, &tid, FUTEX_WAIT, now, 0, 0, 0);
	}
	CHECK(thread_saw == 2 * TLS_THREAD);
	CHECK(tls_thread[1] == 7 && tls_main[1] == 0);
	CHECK(gs_read() == TLS_MAIN);
}

/* While it waits for it, and then lets it go on. */
static void open_gate(void)
{
	struct time32 pause = { 0, PAUSE_NS };
	static uint32_t never;

	CHECK(SC(__NR_futex, &never, FUTEX_WAIT, 0, &pause, 0, 0) ==
	      -ETIMEDOUT_);
	gate = 1;
	CHECK(SC(__NR_futex, &gate, FUTEX_WAKE, 8, 0, 0, 0) <= 1);
}

/* A thread has the TLS that clone(2) and clone3(2) get, in the same GS. */
static void run_clone(void)
{
	struct user_desc d = tls_desc(main_tls(), tls_thread);
	struct clone_args args = { .flags = THREAD_FLAGS };
	long id;

	tls_thread[0] = TLS_THREAD;
	id = do_clone(THREAD_FLAGS, stack + STACK_BYTES, &tid, &d, &tid);
	open_gate();
	join(id);

	tls_thread[1] = 0;
	gate = 0;
	args.stack = (uint32_t)stack;
	args.stack_size = STACK_BYTES;
	args.tls = (uint32_t)&d;
	args.parent_tid = (uint32_t)&tid;
	args.child_tid = (uint32_t)&tid;
	id = do_clone3(&args, sizeof(args));
	open_gate();
	join(id);
}

/* A descriptor that is no TLS makes no thread. */
static void run_clone_bad(void)
{
	struct user_desc good = tls_desc(main_tls(), tls_thread);
	struct user_desc d;
	uint32_t entry;

	CHECK(do_clone(THREAD_FLAGS, stack + STACK_BYTES, &tid,
		       (void *)0xfffffff8U, &tid) == -EFAULT_);
	CHECK(do_clone(THREAD_FLAGS, stack + STACK_BYTES, &tid, 0, &tid) ==
	      -EFAULT_);
	/* Those of the kernel, the LDT's numbers, and "any". */
	for (entry = 0; entry < 40; entry++)
	{
		if (entry >= 12 && entry <= 14)
			continue;
		d = good;
		d.entry_number = entry == 39 ? (uint32_t)-1 : entry;
		CHECK(do_clone(THREAD_FLAGS, stack + STACK_BYTES, &tid, &d,
			       &tid) == -EINVAL_);
	}
	d = good;
	d.contents = MODIFY_LDT_CONTENTS_CODE;
	CHECK(do_clone(THREAD_FLAGS, stack + STACK_BYTES, &tid, &d, &tid) ==
	      -EINVAL_);
	d = good;
	d.seg_32bit = 0;
	CHECK(do_clone(THREAD_FLAGS, stack + STACK_BYTES, &tid, &d, &tid) ==
	      -EINVAL_);
	d = good;
	d.seg_not_present = 1;
	d.base_addr = 1;
	CHECK(do_clone(THREAD_FLAGS, stack + STACK_BYTES, &tid, &d, &tid) ==
	      -EINVAL_);
	CHECK(gs_read() == TLS_MAIN && thread_saw == 0);
}

static int64_t now_ns(void)
{
	struct time64 ts;

	CHECK(SC3(__NR_clock_gettime64, 1, &ts, 0) == 0);
	return ts.sec * 1000000000LL + ts.nsec;
}

/* The timeouts of futex and of futex_time64. */
static void run_futex(void)
{
	static uint32_t word = 5;
	struct time32 t32 = { 0, PAUSE_NS };
	struct time64 t64 = { 0, PAUSE_NS, 0x5a5a5a5a };
	int64_t start = now_ns();
	int64_t end;

	CHECK(SC(__NR_futex, &word, FUTEX_WAIT, 4, 0, 0, 0) == -EAGAIN_);
	CHECK(SC(__NR_futex, &word, FUTEX_WAIT, 5, &t32, 0, 0) == -ETIMEDOUT_);
	end = now_ns();
	CHECK(end - start >= PAUSE_NS && end - start < 100LL * PAUSE_NS);
	CHECK(SC(__NR_futex_time64, &word, FUTEX_WAIT, 5, &t64, 0, 0) ==
	      -ETIMEDOUT_);
	CHECK(now_ns() - end >= PAUSE_NS);
	/* An absolute one, that has passed. */
	t64.sec = 0;
	CHECK(SC(__NR_futex_time64, &word, FUTEX_WAIT_BITSET, 5, &t64, 0,
		 -1) == -ETIMEDOUT_);
	t32.nsec = -1;
	CHECK(SC(__NR_futex, &word, FUTEX_WAIT, 5, &t32, 0, 0) == -EINVAL_);
	t32.sec = -1;
	t32.nsec = 0;
	CHECK(SC(__NR_futex, &word, FUTEX_WAIT, 5, &t32, 0, 0) == -EINVAL_);
	t64.nsec = 1000000000;
	CHECK(SC(__NR_futex_time64, &word, FUTEX_WAIT, 5, &t64, 0, 0) ==
	      -EINVAL_);
	CHECK(SC(__NR_futex, &word, FUTEX_WAIT, 5, 0xfffffffcU, 0, 0) ==
	      -EFAULT_);
	CHECK(SC(__NR_futex, 0xfffffffcU, FUTEX_WAIT, 5, 0, 0, 0) ==
	      -EFAULT_);
	CHECK(SC(__NR_futex, &word, FUTEX_CMP_REQUEUE, 1, 1, &gate, 4) ==
	      -EAGAIN_);
	CHECK(SC(__NR_futex, &word, FUTEX_CMP_REQUEUE, 1, 1, &gate, 5) == 0);
}

struct robust_shared
{
	struct robust_head head;
	struct robust_lock lock[3];
};

/* What the child @what does with its list before it exits. */
static void robust_child(struct robust_shared *s, int what)
{
	uint32_t me = (uint32_t)SC3(__NR_gettid, 0, 0, 0);
	int i;

	s->head.futex_offset = -4;
	s->head.next = &s->lock[0].next;
	s->head.pending = 0;
	for (i = 0; i < 3; i++)
	{
		s->lock[i].futex = me;
		s->lock[i].next = i < 2 ? (void *)&s->lock[i + 1].next
					: (void *)&s->head;
	}
	switch (what)
	{
	case 0:
		s->lock[1].futex = 1;		/* another's */
		break;
	case 1:
		s->head.next = &s->head;
		s->head.pending = &s->lock[2].next;
		break;
	case 2:
		s->lock[1].next = &s->lock[0].next;	/* it never ends */
		break;
	case 3:
		s->lock[0].next = (void *)0xfffffffdU;
		break;
	case 4:
		s->head.futex_offset = 0x7ffffffc;
		break;
	case 5:
		CHECK(SC3(__NR_set_robust_list, 0xfffffff8U, 12, 0) == 0);
		quit(0);
	}
	CHECK(SC3(__NR_set_robust_list, &s->head, 12, 0) == 0);
	quit(0);
}

static void run_robust(void)
{
	/* The locks of the three that are let go, one bit each. */
	static const uint8_t freed[] = { 5, 4, 3, 1, 0, 0 };
	struct robust_shared *s;
	void *head = &head;
	uint32_t len = 0;
	int status;
	int i;
	unsigned int what;

	s = (void *)SC(__NR_mmap2, 0, 4096, 3, 0x21, -1, 0);
	CHECK((uint32_t)s < 0xffffe000U);
	CHECK(SC3(__NR_set_robust_list, &s->head, 24, 0) == -EINVAL_);
	CHECK(SC3(__NR_set_robust_list, &s->head, 12, 0) == 0);
	CHECK(SC3(__NR_get_robust_list, 0, &head, &len) == 0);
	CHECK(head == &s->head && len == 12);
	CHECK(SC3(__NR_set_robust_list, 0, 12, 0) == 0);
	for (what = 0; what < sizeof(freed); what++)
	{
		long pid = SC3(__NR_fork, 0, 0, 0);

		if (pid == 0)
			robust_child(s, (int)what);
		CHECK(SC3(__NR_waitpid, pid, &status, 0) == pid && status == 0);
		for (i = 0; i < 3; i++)
			CHECK((s->lock[i].futex == FUTEX_OWNER_DIED) ==
			      (freed[what] >> i & 1));
	}
}

static __attribute__((used, noreturn)) void start_c(uint32_t *sp)
{
	const char *what = sp[0] > 1 ? (const char *)sp[2] : "";

	if (same(what, "clone"))
		run_clone();
	else if (same(what, "clone-bad"))
		run_clone_bad();
	else if (same(what, "futex"))
		run_futex();
	else if (same(what, "robust"))
		run_robust();
	else
		fail(__FILE__, __LINE__);
	SC3(__NR_write, 1, "# ia32thr ok\n", length("# ia32thr ok\n"));
	quit(0);
}
