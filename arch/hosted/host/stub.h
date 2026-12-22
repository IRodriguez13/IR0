/* SPDX-License-Identifier: GPL-3.0-only */
/**
 * IR0 Kernel - Hosted: the stub of a guest
 *
 * Copyright (C) 2026 Iván Rodriguez
 *
 * File: stub.h
 * Description: A guest is a process of the host that has nothing but the
 *              stub: a few pages of code, copied from the section ir0_stub
 *              of this program, the page it shares with the kernel, and the
 *              stack of its signal handler. Every signal of the guest runs
 *              that handler, which hands the registers to the kernel and
 *              waits for it to give others back. Above the user addresses
 *              of IR0 (mm_user_va_end()), so a guest never maps over it.
 */

#pragma once

#include "../host.h"

#include <linux/filter.h>
#include <stdint.h>

#define STUB_BASE 0x500000000000UL
#define STUB_CODE_SIZE 0x4000UL
#define STUB_DATA (STUB_BASE + STUB_CODE_SIZE)
#define STUB_DATA_SIZE 0x4000UL
/* The stack the stub starts on, then that of its signal handler. */
#define STUB_STACK (STUB_DATA + STUB_DATA_SIZE)
#define STUB_ENTRY_STACK_SIZE 0x4000UL
#define STUB_SIGNAL_STACK_SIZE 0x10000UL
#define STUB_END (STUB_STACK + STUB_ENTRY_STACK_SIZE + STUB_SIGNAL_STACK_SIZE)
/* The end of the user addresses of the host, that the stub empties. */
#define STUB_HOST_TOP 0x7ffffffff000UL

#define STUB_OPS 64
#define STUB_FILTER_MAX 16

/* stub_data.state: who goes on. */
#define STUB_STOPPED 1
#define STUB_RUN 2

/* One change of the guest's memory, done before it runs again. */
struct stub_op
{
	uint64_t va;
	uint64_t size;
	uint64_t phys;
	int32_t prot;
	int32_t unmap;
};

/* The page the kernel and the stub share, at STUB_DATA in the guest. */
struct stub_data
{
	uint32_t state; /* a futex of both processes */
	uint32_t started;
	int32_t ram_fd;
	uint32_t nops;
	uint32_t unmap_all;
	uint32_t vector_size;
	uint64_t cur_tls;
	struct host_guest_stop stop;
	struct stub_op ops[STUB_OPS];
	struct sock_filter filter[STUB_FILTER_MAX];
	struct sock_fprog prog;
	struct host_guest_regs regs;
};

_Static_assert(sizeof(struct stub_data) <= STUB_DATA_SIZE,
	       "the shared page of the stub");

/* The code of the stub, as the linker gathers the section. */
extern const char __start_ir0_stub[];
extern const char __stop_ir0_stub[];

/* stub_<ISA>.c: in the section; at their copies' addresses in the guest. */
void stub_entry(void) __attribute__((noreturn));
void stub_signal(int sig, void *info, void *context);
void stub_restorer(void);
/* stub_<ISA>.c: the filter that sends every system call but its own to it. */
unsigned int stub_filter(struct sock_filter *filter, unsigned int max);
/* stub_<ISA>.c: jump to @entry with the stack at @sp. */
void stub_jump(uintptr_t entry, uintptr_t sp) __attribute__((noreturn));
