/* SPDX-License-Identifier: GPL-3.0-only */
#pragma once
#include <asm-generic/setup.h>

/* Register the x86 power ops (QEMU exit device, 8042 reset, ACPI). */
void x86_platform_register(void);
