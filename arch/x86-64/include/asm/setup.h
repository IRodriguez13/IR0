/* SPDX-License-Identifier: GPL-3.0-only */
#pragma once
#include <asm-generic/setup.h>
#include <stdint.h>

/* Register the x86 power ops (QEMU exit device, 8042 reset, ACPI). */
void x86_platform_register(void);

/* This CPU: allow SSE/x87 in rings 0 and 3 (boot CPU and every AP). */
void x86_cpu_enable_sse(void);

/* This CPU: the Linux PAT layout, slot 1 write-combining (every CPU). */
void x86_cpu_init_pat(void);

/*
 * End of the boot identity map (Linux init_top_pgt, cleanup_highmap()): the
 * kernel root keeps its kernel half, and of the mapping the image runs in
 * only what holds the image. Firmware data is reached by ioremap() after it.
 */
void x86_boot_identity_drop(void);

/* Physical root for an AP's trampoline: identity map plus kernel half. */
uintptr_t x86_trampoline_root(void);
