/* SPDX-License-Identifier: GPL-3.0-only */
/**
 * IR0 Kernel - Hosted: the registers of a guest on x86-64
 *
 * Copyright (C) 2026 Iván Rodriguez
 *
 * File: guest_regs_x86-64.h
 * Description: Where each register is in host_guest_regs.reg: the order of
 *              Linux's mcontext_t gregs, which the host fills for a signal.
 *              Both halves include it: numbers only.
 */

#pragma once

#define GUEST_R8 0
#define GUEST_R9 1
#define GUEST_R10 2
#define GUEST_R11 3
#define GUEST_R12 4
#define GUEST_R13 5
#define GUEST_R14 6
#define GUEST_R15 7
#define GUEST_RDI 8
#define GUEST_RSI 9
#define GUEST_RBP 10
#define GUEST_RBX 11
#define GUEST_RDX 12
#define GUEST_RAX 13
#define GUEST_RCX 14
#define GUEST_RSP 15
#define GUEST_RIP 16
#define GUEST_EFL 17
#define GUEST_CSGSFS 18
#define GUEST_ERR 19
#define GUEST_TRAPNO 20
#define GUEST_OLDMASK 21
#define GUEST_CR2 22
/* The registers a signal frame holds. */
#define GUEST_NGREG 23

/* The 512 bytes of FXSAVE come first in the vector state. */
#define GUEST_FXSAVE_SIZE 512
