/**
 * IR0 Kernel — Core system software
 * Copyright (C) 2026  Iván Rodriguez
 *
 * This file is part of the IR0 Operating System.
 * Distributed under the terms of the GNU General Public License v3.0.
 * See the LICENSE file in the project root for full license information.
 *
 * File: sock_raw.h
 * Description: Received packets for the raw sockets
 */

/* SPDX-License-Identifier: GPL-3.0-only */

#pragma once

#include <stddef.h>
#include <stdint.h>

/* An ICMP message and the header it came under, for every raw socket. */
void raw_sock_deliver(uint32_t src_ip, uint32_t dest_ip, uint8_t ttl,
		      const void *icmp, size_t len);
