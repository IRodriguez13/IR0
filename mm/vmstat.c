/* SPDX-License-Identifier: GPL-3.0-only */
/**
 * IR0 Kernel — Core system software
 * Copyright (C) 2026  Iván Rodriguez
 *
 * File: vmstat.c
 * Description: The global page counters of <ir0/vmstat.h> (Linux mm/vmstat.c).
 */

#include <ir0/vmstat.h>

atomic64_t vm_node_stat[NR_VM_NODE_STAT_ITEMS];
