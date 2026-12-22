/* SPDX-License-Identifier: GPL-3.0-only */
/**
 * IR0 Kernel - Hosted: the CPUs
 *
 * Copyright (C) 2026 Iván Rodriguez
 *
 * File: cpu.c
 * Description: Each CPU of the kernel is a thread of the host. The boot CPU
 *              is the thread main() runs on; the others start when the kernel
 *              brings them up. An IPI is a signal to the thread of its CPU.
 */

#define _GNU_SOURCE

#include "internal.h"

#include <errno.h>
#include <pthread.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/syscall.h>
#include <unistd.h>

/* As NR_CPUS of the kernel: the most the kernel brings up. */
#define HOST_CPUS_MAX 64

struct cpu_start
{
	unsigned int cpu;
	void (*entry)(unsigned int cpu, uintptr_t stack_top);
	uintptr_t stack_top;
};

static unsigned int cpu_count = 1;
static pid_t cpu_tid[HOST_CPUS_MAX];
static __thread unsigned int self_cpu;

int host_cpu_set_count(unsigned int count)
{
	if (count == 0 || count > HOST_CPUS_MAX)
		return -1;
	cpu_count = count;
	return 0;
}

unsigned int host_cpu_count(void)
{
	return cpu_count;
}

unsigned int host_cpu_self(void)
{
	return self_cpu;
}

void host_cpu_boot(void)
{
	cpu_tid[0] = (pid_t)syscall(SYS_gettid);
}

static void *cpu_thread(void *arg)
{
	struct cpu_start start = *(struct cpu_start *)arg;

	free(arg);
	self_cpu = start.cpu;
	__atomic_store_n(&cpu_tid[start.cpu], (pid_t)syscall(SYS_gettid),
			 __ATOMIC_RELEASE);
	host_signals_thread_init();
	start.entry(start.cpu, start.stack_top);
	abort();
}

int host_cpu_start(unsigned int cpu,
		   void (*entry)(unsigned int cpu, uintptr_t stack_top),
		   uintptr_t stack_top)
{
	struct cpu_start *start;
	pthread_attr_t attr;
	pthread_t thread;
	int err;

	if (cpu == 0 || cpu >= cpu_count)
		return -1;
	start = malloc(sizeof(*start));
	if (!start)
		return -1;
	start->cpu = cpu;
	start->entry = entry;
	start->stack_top = stack_top;
	pthread_attr_init(&attr);
	pthread_attr_setdetachstate(&attr, PTHREAD_CREATE_DETACHED);
	err = pthread_create(&thread, &attr, cpu_thread, start);
	pthread_attr_destroy(&attr);
	if (err != 0)
	{
		free(start);
		return -1;
	}
	return 0;
}

/* A signal handler may call it: async-signal-safe. */
void host_cpu_kick(unsigned int cpu)
{
	pid_t tid;
	int saved = errno;

	if (cpu >= cpu_count)
		return;
	tid = __atomic_load_n(&cpu_tid[cpu], __ATOMIC_ACQUIRE);
	if (tid > 0)
		(void)syscall(SYS_tgkill, getpid(), tid, HOST_IPI_SIGNAL);
	errno = saved;
}

/* A stopped CPU: its thread takes no signal again and waits for the end. */
void host_cpu_park(void)
{
	sigset_t all;

	sigfillset(&all);
	pthread_sigmask(SIG_BLOCK, &all, NULL);
	for (;;)
		pause();
}
