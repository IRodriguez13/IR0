/**
 * IR0 Kernel — Core system software
 * Copyright (C) 2026  Iván Rodriguez
 *
 * File: image_pad.c
 * Description: Weight that puts the data, the boot page tables and the end
 *              of the x86-64 test image past 4 MiB, where the image had to
 *              end while it ran at its load address. The boot is the test.
 */

/* SPDX-License-Identifier: GPL-3.0-only */

#include <stdint.h>

#define IMAGE_PAD_BYTES (5U * 1024U * 1024U)

const uint8_t ktest_image_pad[IMAGE_PAD_BYTES] __attribute__((aligned(4096))) = { 1 };
