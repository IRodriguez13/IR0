/* SPDX-License-Identifier: GPL-3.0-only */
#pragma once
#include <asm-generic/setup.h>

/* Register the x86 power ops (QEMU exit device, 8042 reset, ACPI). */
void x86_platform_register(void);

/* This CPU: allow SSE/x87 in rings 0 and 3 (boot CPU and every AP). */
void x86_cpu_enable_sse(void);

/* This CPU: the Linux PAT layout, slot 1 write-combining (every CPU). */
void x86_cpu_init_pat(void);
