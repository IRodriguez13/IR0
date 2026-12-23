/* SPDX-License-Identifier: GPL-3.0-only */
/**
 * IR0 Kernel — Core system software
 * Copyright (C) 2026  Iván Rodriguez
 *
 * File: of.h
 * Description: The device tree in /sys (drivers/of/fdt.c).
 */

#pragma once

/*
 * Publish the blob of the boot snapshot as /sys/firmware/fdt and
 * /sys/firmware/devicetree/base, with /proc/device-tree leading there.
 * 0 when the platform booted without one.
 */
int of_init(void);
