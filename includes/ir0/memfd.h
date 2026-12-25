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
#define IR0_MFD_ALLOW_SEALING 0x0002u
#define IR0_MFD_NOEXEC_SEAL 0x0008u
#define IR0_MFD_EXEC 0x0010u

int64_t sys_memfd_create(const char *uname, unsigned int flags);
