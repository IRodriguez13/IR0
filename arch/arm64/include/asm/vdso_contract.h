/* SPDX-License-Identifier: GPL-3.0-only */
#pragma once
/*
 * Must match arch/arm64/vdso/vdso.lds VDSO_BASE. [vvar] takes the page
 * below it; the signal trampoline (IR0_ARCH_SIGTRAMP_USER_BASE) the one
 * below that.
 */
#define IR0_ARCH_VDSO_HAVE 1
#define IR0_ARCH_VDSO_USER_BASE 0x7fd01000UL
/* The vDSO reads the system counter (Linux VDSO_CLOCKMODE_ARCHTIMER). */
#define VDSO_CLOCKMODE_ARCHTIMER 1
