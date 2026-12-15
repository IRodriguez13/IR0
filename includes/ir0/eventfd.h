/**
 * IR0 Kernel — Core system software
 * Copyright (C) 2026  Iván Rodriguez
 *
 * File: eventfd.h
 * Description: eventfd2 counter fd (pollable event loop primitive).
 */

/* SPDX-License-Identifier: GPL-3.0-only */

#pragma once

#include <stddef.h>
#include <stdint.h>
#include <ir0/types.h>

#define IR0_EFD_CLOEXEC  0x80000u
#define IR0_EFD_NONBLOCK 0x800u
#define IR0_EFD_SEMAPHORE 0x1u

int64_t sys_eventfd2(unsigned int count, int flags);
