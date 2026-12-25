/* SPDX-License-Identifier: GPL-3.0-only */
#pragma once
/* Must match arch/x86-64/vdso/vdso.lds VDSO_BASE. */
#define IR0_ARCH_VDSO_HAVE 1
#define IR0_ARCH_VDSO_USER_BASE 0x7fd00000UL
/* The vDSO reads the TSC (Linux VDSO_CLOCKMODE_TSC). */
#define VDSO_CLOCKMODE_TSC 1
