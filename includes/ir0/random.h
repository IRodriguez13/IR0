/* SPDX-License-Identifier: GPL-3.0-only */
/**
 * IR0 Kernel — Core system software
 * Copyright (C) 2026  Iván Rodriguez
 *
 * File: random.h
 * Description: The kernel's random number generator (drivers/char/random.c).
 */

#pragma once

#include <stddef.h>
#include <stdint.h>

struct file_operations;

/* Seed the generator. Once, at boot, before the first user. */
void random_init(void);

/* Unpredictable bytes, good for keys. Any context; never sleeps. */
void get_random_bytes(void *buf, size_t len);
uint32_t get_random_u32(void);

/* Mix @buf into the input pool, with no claim about its entropy. */
void add_device_randomness(const void *buf, size_t len);
/* Interrupt @irq just came: its moment goes to the pool. */
void add_interrupt_randomness(uint32_t irq);

/* /dev/random and /dev/urandom. */
extern const struct file_operations random_fops;

int64_t sys_getrandom(void *buf, size_t buflen, unsigned int flags);
