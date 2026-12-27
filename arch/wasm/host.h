/* SPDX-License-Identifier: GPL-3.0-only */
/**
 * IR0 Kernel - What IR0 in a WebAssembly engine asks of its host
 *
 * Copyright (C) 2026 Iván Rodriguez
 *
 * File: host.h
 * Description: The imports of the module, all from "ir0", and what it
 *              exports to the host. The host is the page's side: a worker
 *              for each CPU, and one that keeps their timers.
 */

#pragma once

#include <stddef.h>
#include <stdint.h>

#define HOST_IMPORT(n) \
	__attribute__((import_module("ir0"), import_name(#n)))
#define HOST_EXPORT(n) __attribute__((export_name(#n)))

/* --- the module, for the host -------------------------------------------- */

/* Boot with the command line host_cmdline() gives. Never returns. */
void ir0_start(void);
/* A secondary CPU, after the host has given it a worker of its own. */
void ir0_secondary_start(void);
/* Top of that CPU's boot stack: shared memory has one stack unless each
 * instance is given its own. */
uintptr_t ir0_cpu_stack_top(unsigned int cpu);
/* A stack of its own for a task: from ret_from_fork(), or in user mode. */
void ir0_task_start(void *last);
void ir0_user_loop(void);

/*
 * What the host and the CPU share, in memory: ir0_cpu_shared() is its
 * address. The host sets @tick or @ipi, then @any, and wakes who waits on it
 * (Atomics.notify); the CPU writes the time of its next tick and wakes the
 * timer's worker.
 */
struct wasm_cpu_shared
{
	int32_t any;		/* something below is pending */
	int32_t tick;
	int32_t ipi;
	int32_t timer_change;	/* one more for each deadline */
	int64_t deadline_ns;	/* on the clock of host_clock_ns(); 0: none */
};

struct wasm_cpu_shared *ir0_cpu_shared(unsigned int cpu);

/* --- the host, for the module -------------------------------------------- */

/*
 * Stop the stack of @prev here and go on with that of @next. With @sp, @next
 * starts on a new one, in ir0_task_start(), with its shadow stack there.
 * Returns, when somebody switches back, the task that ran before.
 */
HOST_IMPORT(switch) void *host_switch(void *prev, void *next, uintptr_t sp);
/*
 * @task drops the stack it is on and starts ir0_user_loop() at @sp. The host
 * unwinds a dropped stack, and that of a dead task when its address is of
 * another: engines do not collect them in time.
 */
HOST_IMPORT(user) void host_user(void *task, uintptr_t sp) __attribute__((noreturn));

HOST_IMPORT(clock_ns) uint64_t host_clock_ns(void);
HOST_IMPORT(realtime_ns) uint64_t host_realtime_ns(void);
/* Sleep until *@any is not 0. */
HOST_IMPORT(wait) void host_wait(const volatile int32_t *any);
/* The timer's worker reads the deadline of this CPU again. */
HOST_IMPORT(timer_kick) void host_timer_kick(volatile int32_t *change);

HOST_IMPORT(cmdline) size_t host_cmdline(char *buf, size_t size);
HOST_IMPORT(random) void host_random(void *buf, size_t len);
HOST_IMPORT(console_write) void host_console_write(const char *buf, size_t len);
/* The next byte typed, or -1. */
HOST_IMPORT(console_read) int host_console_read(void);
/*
 * The next input packet, or ~0 if none. Bits 0-15 are the Linux event type,
 * 16-31 the code, 32-63 the signed value. The host queues them; this CPU
 * cannot take a message while it waits.
 */
HOST_IMPORT(input_read) uint64_t host_input_read(void);

/* How many CPUs the host started, this worker's CPU, and starting another. */
HOST_IMPORT(cpu_count) unsigned int host_cpu_count(void);
HOST_IMPORT(cpu_self) unsigned int host_cpu_self(void);
HOST_IMPORT(cpu_start) int host_cpu_start(unsigned int cpu);

/* The bytes of a disk, 0 if there is none; and what it does, 0 or -errno. */
HOST_IMPORT(disk_size) uint64_t host_disk_size(unsigned int disk);
HOST_IMPORT(disk_read) int host_disk_read(unsigned int disk, uint64_t offset,
					  void *buf, size_t len);
HOST_IMPORT(disk_write) int host_disk_write(unsigned int disk, uint64_t offset,
					    const void *buf, size_t len);
HOST_IMPORT(disk_flush) int host_disk_flush(unsigned int disk);

/* A host folder as 9P2000.L, the same messages the virtio-9p client sends. */
HOST_IMPORT(share_present) int host_share_present(void);
HOST_IMPORT(p9_exchange) int host_p9_exchange(const void *in, size_t in_len,
					      void *out, size_t out_len);

/* One Ethernet NIC: frames in and out. Present is 0 when Network is off. */
HOST_IMPORT(net_present) int host_net_present(void);
HOST_IMPORT(net_mac) void host_net_mac(uint8_t mac[6]);
HOST_IMPORT(net_send) int host_net_send(const void *frame, size_t len);
/* The next received frame into @frame, its length, or 0 if none. */
HOST_IMPORT(net_recv) int host_net_recv(void *frame, size_t cap);

/* The machine is off: @status is 0, or not after a panic. */
HOST_IMPORT(exit) void host_exit(int status) __attribute__((noreturn));
