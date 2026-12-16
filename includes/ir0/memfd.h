/**
 * IR0 Kernel — Core system software
 * Copyright (C) 2026  Iván Rodriguez
 *
 * File: memfd.h
 * Description: memfd_create + MAP_SHARED fd mmap (POSIX shm / X11 fd path).
 */

/* SPDX-License-Identifier: GPL-3.0-only */

#pragma once

#include <ir0/types.h>
#include <stdint.h>

#define IR0_MFD_CLOEXEC 0x0001u

int64_t sys_memfd_create(const char *uname, unsigned int flags);
