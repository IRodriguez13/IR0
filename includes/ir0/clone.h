/**
 * IR0 Kernel — Core system software
 * Copyright (C) 2026  Iván Rodriguez
 *
 * This file is part of the IR0 Operating System.
 * Distributed under the terms of the GNU General Public License v3.0.
 * See the LICENSE file in the project root for full license information.
 *
 * File: clone.h
 * Description: Linux clone(2) flags (pthread ABI, clone(2))
 */

/* SPDX-License-Identifier: GPL-3.0-only */

#pragma once

/* clone_abi_order(): this ISA's clone(2) argument order to the generic one. */
#include <asm/clone.h>
/* The flags of clone(2) and struct clone_args. */
#include <linux/sched.h>
