/* SPDX-License-Identifier: GPL-3.0-only */
/**
 * IR0 Kernel — Core system software
 * Copyright (C) 2026  Iván Rodriguez
 *
 * File: memdev.h
 * Description: The memory devices (drivers/char/mem.c).
 */

#pragma once

struct file_operations;

extern const struct file_operations null_fops;
extern const struct file_operations zero_fops;
extern const struct file_operations full_fops;
