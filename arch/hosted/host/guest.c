/* SPDX-License-Identifier: GPL-3.0-only */
/**
 * IR0 Kernel - Hosted: the guest of the CPU
 *
 * Copyright (C) 2026 Iván Rodriguez
 *
 * File: guest.c
 * Description: One process of the host runs the user code of the CPU, each
 *              task's in turn, as a CPU in user mode does. It starts as a
 *              copy of this program, made only of the stub (stub.h) once it
 *              unmapped the rest, and under a seccomp filter: no system call
 *              of user code reaches the host, they all stop the guest.
 */

#define _GNU_SOURCE

#include "internal.h"
#include "stub.h"

#include <errno.h>
#include <linux/futex.h>
#include <signal.h>
#include <stddef.h>
#include <stdio.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/prctl.h>
#include <sys/rseq.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

/* How long a wait for the guest goes before it checks the guest is alive. */
#define GUEST_ALIVE_CHECK_NS 1000000000L
#define GUEST_NSIG 64
#define GUEST_SIGSET_SIZE 8
#define STUB_NAME "IR0 user"
/* The kernel's flag for a handler that brings its own return (libc hides it). */
#define GUEST_SA_RESTORER 0x04000000UL
#define GUEST_PAGE_SIZE 4096
/* What glibc registers, whatever the size it tells (struct rseq). */
#define GUEST_RSEQ_LEN 32U

/* rt_sigaction(2) as the kernel takes it, to give the stub's restorer. */
struct guest_sigaction
{
	uintptr_t handler;
	unsigned long flags;
	uintptr_t restorer;
	uint64_t mask;
};

/*
 * The guest of this thread's CPU. The kernel enters the guest with its
 * interrupts off, so no task switch moves a call of this file to another
 * thread halfway.
 */
static __thread struct stub_data *stub;
static __thread pid_t stub_pid;
static __thread volatile int stub_running;
static __thread volatile int stub_kicked; /* SIGALRM sent in this run */

static const int guest_signals[] = {
	SIGSYS, SIGSEGV, SIGBUS, SIGILL, SIGFPE, SIGTRAP, SIGALRM,
};

static uintptr_t in_stub(const void *symbol)
{
	return STUB_BASE + ((uintptr_t)symbol - (uintptr_t)__start_ir0_stub);
}

static long futex(uint32_t *word, int op, uint32_t value,
		  const struct timespec *timeout)
{
	return syscall(SYS_futex, word, op, value, timeout, NULL, 0);
}

static void child_fail(const char *what)
{
	char line[128];
	int len = snprintf(line, sizeof(line), "hosted: guest: %s: %s\n", what,
			   strerror(errno));

	if (len > 0)
		(void)!write(STDERR_FILENO, line, (size_t)len);
	_exit(1);
}

static void *map_fixed(uintptr_t va, size_t size)
{
	void *p = mmap((void *)va, size, PROT_READ | PROT_WRITE,
		       MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED_NOREPLACE, -1, 0);

	if (p == MAP_FAILED || p != (void *)va)
		child_fail("mmap");
	return p;
}

/*
 * The host writes the thread's rseq area, in this program's TLS, each time
 * it returns to it: the stub is about to unmap that.
 */
static void rseq_unregister(void)
{
	void *area = (char *)__builtin_thread_pointer() + __rseq_offset;

	if (__rseq_size == 0)
		return;
	if (syscall(SYS_rseq, area, __rseq_size, RSEQ_FLAG_UNREGISTER,
		    RSEQ_SIG) != 0 &&
	    syscall(SYS_rseq, area, GUEST_RSEQ_LEN, RSEQ_FLAG_UNREGISTER,
		    RSEQ_SIG) != 0)
		child_fail("rseq");
}

/* The copy of this program becomes the stub, then the guest. */
static void __attribute__((noreturn)) child(pid_t parent)
{
	size_t code = (size_t)(__stop_ir0_stub - __start_ir0_stub);
	struct guest_sigaction sa;
	uint64_t none = 0;
	stack_t ss;
	int sig;
	size_t i;

	if (prctl(PR_SET_PDEATHSIG, SIGKILL) != 0 || getppid() != parent)
		_exit(1);
	/* The terminal's signals are the kernel's, not the guest's. */
	(void)setpgid(0, 0);
	(void)prctl(PR_SET_NAME, STUB_NAME);
	rseq_unregister();
	if (code > STUB_CODE_SIZE)
		child_fail("stub too large");
	/*
	 * Whatever this copy of the program had at the stub's addresses goes:
	 * the sanitizers reserve some there (ASan's allocator), and nothing of
	 * the program is left once the stub runs.
	 */
	if (munmap((void *)STUB_BASE, STUB_END - STUB_BASE) != 0)
		child_fail("munmap");
	memcpy(map_fixed(STUB_BASE, STUB_CODE_SIZE), __start_ir0_stub, code);
	if (mprotect((void *)STUB_BASE, STUB_CODE_SIZE, PROT_READ | PROT_EXEC))
		child_fail("mprotect");
	if (mremap(stub, STUB_DATA_SIZE, STUB_DATA_SIZE,
		   MREMAP_MAYMOVE | MREMAP_FIXED, (void *)STUB_DATA) == MAP_FAILED)
		child_fail("mremap");
	map_fixed(STUB_STACK, STUB_ENTRY_STACK_SIZE + STUB_SIGNAL_STACK_SIZE);
	memset(&ss, 0, sizeof(ss));
	ss.ss_sp = (void *)(STUB_STACK + STUB_ENTRY_STACK_SIZE);
	ss.ss_size = STUB_SIGNAL_STACK_SIZE;
	if (sigaltstack(&ss, NULL) != 0)
		child_fail("sigaltstack");

	/* The handlers of this program are about to be unmapped. */
	memset(&sa, 0, sizeof(sa));
	for (sig = 1; sig <= GUEST_NSIG; sig++)
		(void)syscall(SYS_rt_sigaction, sig, &sa, NULL,
			      GUEST_SIGSET_SIZE);
	sa.handler = in_stub((const void *)stub_signal);
	sa.flags = SA_SIGINFO | SA_ONSTACK | GUEST_SA_RESTORER;
	sa.restorer = in_stub((const void *)stub_restorer);
	sa.mask = ~(uint64_t)0;
	for (i = 0; i < sizeof(guest_signals) / sizeof(guest_signals[0]); i++)
	{
		if (syscall(SYS_rt_sigaction, guest_signals[i], &sa, NULL,
			    GUEST_SIGSET_SIZE) != 0)
			child_fail("rt_sigaction");
	}
	if (syscall(SYS_rt_sigprocmask, SIG_SETMASK, &none, NULL,
		    GUEST_SIGSET_SIZE) != 0)
		child_fail("rt_sigprocmask");
	stub_jump(in_stub((const void *)stub_entry),
		  STUB_STACK + STUB_ENTRY_STACK_SIZE);
}

static void stub_dead(void)
{
	int status = 0;
	char line[96];
	int len;

	if (waitpid(stub_pid, &status, WNOHANG) != stub_pid)
		return;
	len = snprintf(line, sizeof(line),
		       "hosted: the guest process ended (status %#x)\n",
		       (unsigned int)status);
	if (len > 0)
		host_console_write(line, (size_t)len);
	host_exit(1);
}

/* Until the stub has stopped; one that ended takes the kernel with it. */
static void stub_wait(void)
{
	struct timespec timeout = { 0, GUEST_ALIVE_CHECK_NS };
	uint32_t state;

	while ((state = __atomic_load_n(&stub->state, __ATOMIC_ACQUIRE)) !=
	       STUB_STOPPED)
	{
		if (futex(&stub->state, FUTEX_WAIT, state, &timeout) != 0 &&
		    errno == ETIMEDOUT)
			stub_dead();
	}
}

static void stub_start(void)
{
	void *shared = mmap(NULL, STUB_DATA_SIZE, PROT_READ | PROT_WRITE,
			    MAP_SHARED | MAP_ANONYMOUS, -1, 0);
	pid_t parent = getpid();
	pid_t pid;

	if (shared == MAP_FAILED)
	{
		perror("hosted: guest");
		host_exit(1);
	}
	stub = shared;
	stub->ram_fd = host_ram_fd();
	stub->prog.len = (unsigned short)stub_filter(stub->filter,
						     STUB_FILTER_MAX);
	stub->prog.filter =
		(struct sock_filter *)(STUB_DATA +
				       offsetof(struct stub_data, filter));
	pid = (pid_t)syscall(SYS_clone, SIGCHLD, NULL, NULL, NULL, NULL);
	if (pid == 0)
		child(parent);
	if (pid < 0)
	{
		perror("hosted: guest");
		host_exit(1);
	}
	stub_pid = pid;
	stub_wait();
}

void host_guest_run(struct host_guest_regs *regs, struct host_guest_stop *stop,
		    const volatile int *pending)
{
	if (!stub)
		stub_start();
	memcpy(&stub->regs, regs, sizeof(*regs));
	/* The timer sees the guest run from here (host_guest_interrupt()). */
	stub_kicked = 0;
	__atomic_store_n(&stub_running, 1, __ATOMIC_SEQ_CST);
	if (*pending)
	{
		__atomic_store_n(&stub_running, 0, __ATOMIC_SEQ_CST);
		memset(stop, 0, sizeof(*stop));
		stop->why = HOST_GUEST_INTERRUPT;
		return;
	}
	__atomic_store_n(&stub->state, STUB_RUN, __ATOMIC_RELEASE);
	futex(&stub->state, FUTEX_WAKE, 1, NULL);
	stub_wait();
	__atomic_store_n(&stub_running, 0, __ATOMIC_SEQ_CST);
	memcpy(regs, &stub->regs, sizeof(*regs));
	memcpy(stop, &stub->stop, sizeof(*stop));
}

/* A signal handler: a stub that stopped already takes it when it runs. */
void host_guest_interrupt(void)
{
	int saved = errno;

	/* Once a run: handlers that nest on this one need not ask again. */
	if (__atomic_load_n(&stub_running, __ATOMIC_SEQ_CST) && !stub_kicked)
	{
		stub_kicked = 1;
		kill(stub_pid, SIGALRM);
	}
	errno = saved;
}

void host_guest_map(uintptr_t va, uint64_t phys, int prot)
{
	struct stub_op *op;

	/* A change the stub has no room for is left out: the page faults. */
	if (!stub || stub->nops == STUB_OPS)
		return;
	op = &stub->ops[stub->nops++];
	op->va = va;
	op->size = GUEST_PAGE_SIZE;
	op->phys = phys;
	op->prot = prot;
	op->unmap = 0;
}

void host_guest_unmap(uintptr_t va, size_t size)
{
	struct stub_op *op;

	if (!stub)
		return;
	if (stub->nops == STUB_OPS)
	{
		host_guest_unmap_all();
		return;
	}
	op = &stub->ops[stub->nops++];
	op->va = va;
	op->size = size;
	op->phys = 0;
	op->prot = 0;
	op->unmap = 1;
}

void host_guest_unmap_all(void)
{
	if (!stub)
		return;
	stub->unmap_all = 1;
	stub->nops = 0;
}
