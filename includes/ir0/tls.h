/**
 * IR0 Kernel — Core system software
 * Copyright (C) 2026  Iván Rodriguez
 *
 * File: tls.h
 * Description: User TLS base facade (x86 FS.base / ARM TPIDR_EL0 / RISC-V tp).
 */

/* SPDX-License-Identifier: GPL-3.0-only */

#pragma once

#include <stdint.h>

struct task;

void tls_set_base(uint64_t base);
void tls_restore_current(void);
/*
 * The user base registers an ISA has besides the TLS one (x86-64: GS):
 * arch_prctl(2) @code on @t, the current task (-EINVAL where there are
 * none), and their reset when @t execs a new image.
 */
int64_t tls_arch_prctl(struct task *t, int code, unsigned long addr);
void tls_flush_thread(struct task *t);

static inline void set_tls(uint64_t base)
{
	tls_set_base(base);
}

static inline void set_user_tls(uint64_t base)
{
	set_tls(base);
}

static inline void tls_invalidate(void)
{
}
