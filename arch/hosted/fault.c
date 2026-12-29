/* SPDX-License-Identifier: GPL-3.0-only */
/**
 * IR0 Kernel - Hosted: faults
 *
 * Copyright (C) 2026 Iván Rodriguez
 *
 * File: fault.c
 * Description: A signal of the host about the kernel itself is a bug: say what
 *              it was, where, and who called, and stop.
 */

#include "host.h"

#include <asm/debugreg.h>
#include <ir0/cpu.h>
#include <ir0/extable.h>
#include <ir0/fault.h>
#include <ir0/ktm/klog.h>
#include <ir0/oops.h>
#include <ir0/oops_port.h>
#include <ir0/process.h>
#include <stdint.h>
#include <string.h>

/* Signal numbers of Linux, which every host of hosted is. */
#define HOST_SIGILL 4U
#define HOST_SIGTRAP 5U
#define HOST_SIGBUS 7U
#define HOST_SIGFPE 8U
#define HOST_SIGSEGV 11U

/* Where the backtrace of the panic starts: the fault, or the panic itself. */
static uintptr_t trace_ip;
static uintptr_t trace_fp;

/* No instruction here may fault: the copies walk the tables (<asm/uaccess.h>). */
uintptr_t search_exception_tables(uintptr_t ip)
{
	(void)ip;
	return 0;
}

static enum ir0_fault_kind fault_kind(unsigned int signal)
{
	switch (signal)
	{
	case HOST_SIGSEGV:
	case HOST_SIGBUS:
		return IR0_FAULT_PAGE;
	case HOST_SIGILL:
		return IR0_FAULT_ILLEGAL_INSN;
	case HOST_SIGFPE:
		return IR0_FAULT_ARITHMETIC;
	case HOST_SIGTRAP:
		return IR0_FAULT_BREAKPOINT;
	default:
		return IR0_FAULT_OTHER;
	}
}

void hosted_fault(const struct host_fault *from)
{
	process_t *current = process_get_current();
	struct ir0_fault fault;

	disable_interrupts();
	memset(&fault, 0, sizeof(fault));
	fault.kind = fault_kind((unsigned int)from->signal);
	fault.hw_code = (unsigned int)from->signal;
	fault.addr = from->addr;
	fault.ip = from->ip;
	fault.sp = from->sp;
	fault.write = from->write;
	if (!trace_ip)
	{
		trace_ip = from->ip;
		trace_fp = from->fp;
	}
	panic_note_fault(&fault, current ? (unsigned int)current->task.pid : 0U,
			 current ? current->comm : NULL);
	panicex("fault in the kernel", PANIC_KERNEL_BUG, __FILE__, __LINE__,
		__func__);
}

void ir0_oops_show_fault_regs(const struct ir0_fault *fault)
{
	if (!fault)
		return;
	klog_print("signal=");
	klog_hex32(fault->hw_code);
	klog_print("\nfault_ip=");
	klog_hex64((uint64_t)fault->ip);
	klog_print(" fault_sp=");
	klog_hex64((uint64_t)fault->sp);
	klog_print("\n");
}

const char *ir0_oops_user_fault_extra(const struct ir0_fault *fault,
				      struct process *proc,
				      const char *classify)
{
	(void)fault;
	(void)proc;
	return classify;
}

/* The host reads the frames, so a broken stack cannot fault again. */
void dump_stack_trace(void)
{
	klog_print("\n--- STACK TRACE ---\n");
	if (trace_ip)
		host_backtrace(trace_ip, trace_fp);
	else
		host_backtrace((uintptr_t)__builtin_return_address(0),
			       (uintptr_t)__builtin_frame_address(0));
}

void ir0_oops_dump_arch_extra(void)
{
	dump_stack_trace();
}

void dump_registers(void)
{
}

/* The debug registers are the host's to give: gdb is there instead. */
int cpu_has_debug_registers(void)
{
	return 0;
}

void debug_reg_write(unsigned int regno, uint64_t value)
{
	(void)regno;
	(void)value;
}

/* A #DB of the guest is a step: that is all it can ask the host for. */
uint64_t debug_reg_read(unsigned int regno)
{
	return regno == 6 ? DR6_RESERVED ^ DR_STEP : 0;
}

void debug_state_init(void)
{
}
