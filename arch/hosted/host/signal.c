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

#define NSEC_PER_SEC 1000000000ULL

static char fault_stack[256 * 1024] __attribute__((aligned(16)));

static void on_timer(int sig)
{
	int saved = errno;

	(void)sig;
	hosted_timer_signal();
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
	stack.ss_sp = fault_stack;
	stack.ss_size = sizeof(fault_stack);
	if (sigaltstack(&stack, NULL) != 0)
		abort();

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
}

/* The timer of the one CPU: one-shot, set again by every interrupt. */
static timer_t host_timer;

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
	ev.sigev_notify = SIGEV_SIGNAL;
	ev.sigev_signo = SIGALRM;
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
	sigprocmask(SIG_BLOCK, &alarm, &old);
	if (!*pending)
		sigsuspend(&old);
	sigprocmask(SIG_SETMASK, &old, NULL);
}
