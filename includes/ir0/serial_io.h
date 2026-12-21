/* SPDX-License-Identifier: GPL-3.0-only */
/**
 * IR0 Kernel — Core system software
 * Copyright (C) 2025  Iván Rodriguez
 *
 * This file is part of the IR0 Operating System.
 * Distributed under the terms of the GNU General Public License v3.0.
 * See the LICENSE file in the project root for full license information.
 *
 * File: serial_io.h
 * Description: IR0 kernel source/header file
 */

// SPDX-License-Identifier: GPL-3.0-only
#ifndef IR0_SERIAL_IO_H
#define IR0_SERIAL_IO_H

#include <stdint.h>

void serial_init(void);
void serial_putchar(char c);
void serial_print(const char *str);
void serial_print_hex32(uint32_t num);
void serial_print_hex64(uint64_t num);
char serial_read_char(void);
int serial_try_read_char(void);
/* 1 when the receiver holds a byte, 0 otherwise. Does not consume it. */
int serial_rx_ready(void);

#endif /* IR0_SERIAL_IO_H */
