/* SPDX-License-Identifier: GPL-3.0-only */
/**
 * IR0 Kernel — Core system software
 * Copyright (C) 2026  Iván Rodriguez
 *
 * File: base.h
 * Description: What the files of drivers/base share.
 */

#pragma once

#include <ir0/device.h>

int cpu_dev_init(void);
/* /sys/devices/system/cpu/cpuN/topology (topology.c). */
extern const struct attribute_group topology_attr_group;
/* /sys/devices/system/cpu/cpuN/cache (cacheinfo.c). */
int cache_add_dev(struct device *cpu_dev);
/* A cpumask as Linux's %*pb: hex, 32-bit groups, nr_cpu_ids bits wide. */
int cpumap_print_mask(char *buf, size_t size, uint64_t mask);
