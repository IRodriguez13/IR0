/* SPDX-License-Identifier: GPL-3.0-only */
/**
 * IR0 Kernel - Hosted: signals of the host
 *
 * Copyright (C) 2026 Iván Rodriguez
 *
 * File: signal.c
 * Description: Signals are the interrupts and the exceptions of the machine.
 */

#define _GNU_SOURCE

#include "../host.h"
#include "internal.h"

#include <errno.h>
#include <signal.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <sys/mman.h>
#include <sys/syscall.h>
#include <unistd.h>

#define NSEC_PER_SEC 1000000000ULL

/* Each CPU's thread handles its faults on a stack of its own. */
#define FAULT_STACK_SIZE (256 * 1024)

static char boot_fault_stack[FAULT_STACK_SIZE] __attribute__((aligned(16)));

static void on_timer(int sig)
{
	int saved = errno;

	(void)sig;
	hosted_timer_signal();
	errno = saved;
}

static void on_ipi(int sig)
{
	int saved = errno;

	(void)sig;
	hosted_ipi_signal();
	errno = saved;
}

static void on_fault(int sig, siginfo_t *info, void *context)
{
	struct host_fault fault;

	memset(&fault, 0, sizeof(fault));
	fault.signal = sig;
	if (sig == SIGSEGV || sig == SIGBUS)
		fault.addr = (uintptr_t)info->si_addr;
	host_fault_registers(context, &fault);
	hosted_fault(&fault);
}

void host_signals_init(void)
{
	static const int faults[] = { SIGSEGV, SIGBUS, SIGILL, SIGFPE, SIGTRAP };
	struct sigaction sa;
	stack_t stack;
	size_t i;

	memset(&stack, 0, sizeof(stack));
	stack.ss_sp = boot_fault_stack;
	stack.ss_size = sizeof(boot_fault_stack);
	if (sigaltstack(&stack, NULL) != 0)
		abort();
	host_cpu_boot();

	memset(&sa, 0, sizeof(sa));
	sa.sa_sigaction = on_fault;
	/* NODEFER: a fault of the panic itself has to be told, not to kill. */
	sa.sa_flags = SA_SIGINFO | SA_ONSTACK | SA_NODEFER;
	sigfillset(&sa.sa_mask);
	for (i = 0; i < sizeof(faults) / sizeof(faults[0]); i++)
		sigdelset(&sa.sa_mask, faults[i]);
	for (i = 0; i < sizeof(faults) / sizeof(faults[0]); i++)
	{
		if (sigaction(faults[i], &sa, NULL) != 0)
			abort();
	}
	memset(&sa, 0, sizeof(sa));
	sa.sa_handler = on_ipi;
	/* As the timer's: the handler may switch tasks (host_timer_start()). */
	sa.sa_flags = SA_RESTART | SA_NODEFER;
	if (sigaction(HOST_IPI_SIGNAL, &sa, NULL) != 0)
		abort();
}

/* A CPU's thread, before it runs the kernel: the handlers are the process's. */
void host_signals_thread_init(void)
{
	stack_t stack;

	memset(&stack, 0, sizeof(stack));
	stack.ss_sp = mmap(NULL, FAULT_STACK_SIZE, PROT_READ | PROT_WRITE,
			   MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
	stack.ss_size = FAULT_STACK_SIZE;
	if (stack.ss_sp == MAP_FAILED || sigaltstack(&stack, NULL) != 0)
		abort();
}

/* The timer of this thread's CPU: one-shot, set again by every interrupt. */
static __thread timer_t host_timer;

int host_timer_set(uint64_t delay_ns)
{
	struct itimerspec its;

	memset(&its, 0, sizeof(its));
	if (delay_ns == 0)
		delay_ns = 1;
	its.it_value.tv_sec = (time_t)(delay_ns / NSEC_PER_SEC);
	its.it_value.tv_nsec = (long)(delay_ns % NSEC_PER_SEC);
	return timer_settime(host_timer, 0, &its, NULL) == 0 ? 0 : -errno;
}

int host_timer_start(uint64_t first_ns)
{
	struct sigaction sa;
	struct sigevent ev;

	memset(&sa, 0, sizeof(sa));
	sa.sa_handler = on_timer;
	/*
	 * NODEFER: the handler may switch to another task and come back much
	 * later. The kernel half keeps its own mask of interrupts.
	 */
	sa.sa_flags = SA_RESTART | SA_NODEFER;
	if (sigaction(SIGALRM, &sa, NULL) != 0)
		return -errno;

	memset(&ev, 0, sizeof(ev));
	/* To the thread of the CPU that starts it, not to any thread. */
	ev.sigev_notify = SIGEV_THREAD_ID;
	ev.sigev_signo = SIGALRM;
	ev._sigev_un._tid = (pid_t)syscall(SYS_gettid);
	if (timer_create(CLOCK_MONOTONIC, &ev, &host_timer) != 0)
		return -errno;
	return host_timer_set(first_ns);
}

void host_wait_signal(const volatile int *pending)
{
	sigset_t alarm;
	sigset_t old;

	sigemptyset(&alarm);
	sigaddset(&alarm, SIGALRM);
	sigaddset(&alarm, HOST_IPI_SIGNAL);
	pthread_sigmask(SIG_BLOCK, &alarm, &old);
	if (!*pending)
		sigsuspend(&old);
	pthread_sigmask(SIG_SETMASK, &old, NULL);
}
