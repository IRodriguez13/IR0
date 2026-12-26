/* SPDX-License-Identifier: GPL-3.0-only */
/**
 * IR0 Kernel — Core system software
 * Copyright (C) 2025  Iván Rodriguez
 *
 * This file is part of the IR0 Operating System.
 * Distributed under the terms of the GNU General Public License v3.0.
 * See the LICENSE file in the project root for full license information.
 *
 * File: processor.h
 * Description: Fault-address and CPU-wait accessors every ISA implements.
 */

#pragma once

#include <stdint.h>

uintptr_t read_fault_address(void);

/* Who called this function (Linux _RET_IP_), where the ISA can tell. */
#ifndef _RET_IP_
#define _RET_IP_ __builtin_return_address(0)
#endif

