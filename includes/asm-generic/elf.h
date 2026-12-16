/**
 * IR0 Kernel — Core system software
 * Copyright (C) 2026  Iván Rodriguez
 *
 * This file is part of the IR0 Operating System.
 * Distributed under the terms of the GNU General Public License v3.0.
 * See the LICENSE file in the project root for full license information.
 *
 * File: elf.h
 * Description: ELF e_machine accepted by this kernel build (portable loader).
 */

/* SPDX-License-Identifier: GPL-3.0-only */

#pragma once

#include <stdint.h>

/** Return non-zero when @machine belongs to the selected ISA backend. */
int elf_machine_supported(uint16_t machine);
