/* SPDX-License-Identifier: GPL-3.0-only */
/**
 * IR0 Kernel - The in-kernel suite on WebAssembly
 *
 * Copyright (C) 2026 Iván Rodriguez
 *
 * File: ktest_wrap.c
 * Description: What tests/ktest takes for granted and this port has not, put
 *              in place by the linker (--wrap, scripts/make/platform/
 *              wasm-link.mk) so that the suite is the same for every ISA.
 */

#include <ir0/clock.h>
#include <ir0/ktm/klog.h>
#include <stdint.h>
#include <tests/ktest/ktest_harness.h>
#include <wasm.h>

uint64_t __real_clock_get_tick_count(void);
uint64_t __wrap_clock_get_tick_count(void);

/* Two cases wait for a tick reading only this: it is taken here. */
uint64_t __wrap_clock_get_tick_count(void)
{
	wasm_irq_poll();
	return __real_clock_get_tick_count();
}

/* scripts/make/wasm.mk counts these lines: the runner says "ok" of them. */
#define NOT_HERE(test, why) \
	void __wrap_ktest_##test(void); \
	void __wrap_ktest_##test(void) \
	{ \
		KTEST_BEGIN(#test); \
		klog_print("wasm-tests: not run: " #test ": " why "\n"); \
	}

NOT_HERE(proc_cpuinfo_contract, "it wants x86's vendor_id")
NOT_HERE(devfs_hci_open_contract, "there is no Bluetooth controller")
NOT_HERE(signal_segv_deliver_irq_frame, "it builds an x86-64 frame")
NOT_HERE(user_root_holds_no_kernel_page, "it wants the kernel above the programs in one address space")
