/* SPDX-License-Identifier: GPL-3.0-only */
/**
 * IR0 Kernel — Core system software
 * Copyright (C) 2026  Iván Rodriguez
 *
 * This file is part of the IR0 Operating System.
 * Distributed under the terms of the GNU General Public License v3.0.
 * See the LICENSE file in the project root for full license information.
 *
 * File: ia32_syscall.h
 * Description: System calls of the 32-bit ABI, by int $0x80.
 */

#pragma once

#include <stdint.h>

/*
 * @stack: the frame isr_handler64() gets, left as the task returns through
 * it. Returns with interrupts masked and the exit work done.
 */
void ia32_syscall(uint64_t *stack);

/* sigreturn(2) and rt_sigreturn(2) of i386: what goes back in EAX. */
int64_t ia32_sigreturn(void);
int64_t ia32_rt_sigreturn(void);
