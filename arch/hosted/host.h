/* SPDX-License-Identifier: GPL-3.0-only */
/**
 * IR0 Kernel - What IR0 as a program asks of the host
 *
 * Copyright (C) 2026 Iván Rodriguez
 *
 * File: host.h
 * Description: The only header both halves of the port include: the kernel
 *              half, built with the headers of IR0, and arch/hosted/host/,
 *              built with those of the host's libc. Integers and pointers
 *              only: the two define the same types differently.
 */

#pragma once

#include <stddef.h>
#include <stdint.h>

/* The ISA's registers of a guest, ordered as arch/hosted/guest_regs_<ISA>.h. */
#define HOST_GUEST_REGS 32
/* Its vector state, as the ISA saves it for a signal handler. */
#define HOST_GUEST_VECTOR 4096

/* Why a guest stopped. */
#define HOST_GUEST_SYSCALL 1
#define HOST_GUEST_FAULT 2
#define HOST_GUEST_INTERRUPT 3

/* What a page of the guest allows. */
#define HOST_GUEST_READ 1
#define HOST_GUEST_WRITE 2
#define HOST_GUEST_EXEC 4

/* --- the kernel half, for the host ------------------------------------- */

/* A signal the kernel did not ask for: an exception of the CPU. */
struct host_fault
{
	int signal;
	int write;	/* of a memory access */
	uintptr_t addr; /* what it touched, for SIGSEGV and SIGBUS */
	uintptr_t ip;
	uintptr_t sp;
	uintptr_t fp;
};

/* Boot with @cmdline on @ram_size bytes of memory. Never returns. */
void hosted_start(const char *cmdline, size_t ram_size) __attribute__((noreturn));
/* The timer of the CPU went off; runs in a signal handler. */
void hosted_timer_signal(void);
void hosted_ipi_signal(void);
/* Runs on a stack of its own, as the fault may be the end of the stack. */
void hosted_fault(const struct host_fault *fault);

/* --- the host, for the kernel half ------------------------------------- */

/* All of RAM at @va, shared with the processes that will run the guests. */
int host_ram_map(uintptr_t va, size_t size);
/* Zeroed memory of the kernel alone at @va. */
int host_memory_map(uintptr_t va, size_t size);
void host_memory_unmap(uintptr_t va, size_t size);

/* Nanoseconds since some fixed time, and since 1970. */
uint64_t host_clock_ns(void);
uint64_t host_realtime_ns(void);
void host_delay_ns(uint64_t ns);

/* hosted_timer_signal() once, @first_ns from now; host_timer_set() again. */
/*
 * The CPUs: a thread of the host each. host_cpu_start() runs @entry on a
 * new thread for @cpu; host_cpu_kick() sends that thread an IPI.
 */
unsigned int host_cpu_count(void);
unsigned int host_cpu_self(void);
int host_cpu_start(unsigned int cpu,
		   void (*entry)(unsigned int cpu, uintptr_t stack_top),
		   uintptr_t stack_top);
void host_cpu_kick(unsigned int cpu);
void host_cpu_park(void) __attribute__((noreturn));

int host_timer_start(uint64_t first_ns);
/* hosted_timer_signal() once, @delay_ns from now (at least 1 ns). */
int host_timer_set(uint64_t delay_ns);
/*
 * Sleep until a signal, unless *@pending: the check and the sleep are one
 * step, so a signal between them is not lost.
 */
void host_wait_signal(const volatile int *pending);

int host_random(void *buf, size_t len);

void host_console_write(const char *buf, size_t len);
/* The next byte typed, or -1. */
int host_console_read(void);

/* The disks of the command line, in its order: the bytes of one, 0 if none. */
uint64_t host_disk_size(unsigned int disk);
int host_disk_read(unsigned int disk, uint64_t offset, void *buf, size_t len);
int host_disk_write(unsigned int disk, uint64_t offset, const void *buf,
		    size_t len);
int host_disk_flush(unsigned int disk);

/*
 * The socket of ktm=PATH: is there one, and all of @len to or from whoever
 * connects to it, waited for the first time. 0, or -errno when they left.
 */
int host_link_present(void);
int host_link_receive(void *buf, size_t len);
int host_link_send(const void *buf, size_t len);

/*
 * The address sanitizer, in a build with it: these bytes are not to be
 * touched, or are again; the stack in use is about to be another, and has
 * just changed from the one it returns.
 */
void host_poison(const void *addr, size_t size);
void host_unpoison(const void *addr, size_t size);
void host_stack_switch(const void *bottom, size_t size);
void host_stack_switched(const void **bottom_old, size_t *size_old);

/* The calls that led to @ip, whose frame is @fp, on the console. */
void host_backtrace(uintptr_t ip, uintptr_t fp);
void host_exit(int status) __attribute__((noreturn));

/*
 * --- guests -----------------------------------------------------------------
 *
 * User code runs in a process of the host, the guest of the CPU: its system
 * calls, faults and the interrupts of the CPU stop it and come back here.
 * Its memory is the pages of RAM that the kernel half maps in it, which it
 * may drop at any time: a page the guest touches and does not have is a
 * fault, that the kernel half answers with host_guest_map().
 */

struct host_guest_regs
{
	uint64_t reg[HOST_GUEST_REGS];
	uint64_t tls;
	uint8_t vector[HOST_GUEST_VECTOR] __attribute__((aligned(64)));
};

struct host_guest_stop
{
	int why;
	int signal;	/* of the host, for a fault: Linux numbers */
	int code;	/* its si_code */
	uintptr_t addr; /* what it touched */
};

/* Runs @regs until they stop, or *@pending is set: an interrupt. */
void host_guest_run(struct host_guest_regs *regs,
		    struct host_guest_stop *stop, const volatile int *pending);
/* From the timer: the guest of this CPU, if one runs, stops. */
void host_guest_interrupt(void);
/* Before the guest runs again: the page at @va is @phys of RAM. */
void host_guest_map(uintptr_t va, uint64_t phys, int prot);
/* Before the guest runs again: it has nothing of @size bytes at @va. */
void host_guest_unmap(uintptr_t va, size_t size);
/* Before the guest runs again: it has no memory at all. */
void host_guest_unmap_all(void);
