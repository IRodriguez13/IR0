/* SPDX-License-Identifier: GPL-3.0-only */
/**
 * IR0 Kernel — Core system software
 * Copyright (C) 2026  Iván Rodriguez
 *
 * File: printk.h
 * Description: The kernel log as userspace reads it (syslog(2), /dev/kmsg).
 */

#pragma once

#include <ir0/wait.h>
#include <stdint.h>

struct file_operations;

/* Woken once per tick while records are written. */
extern wait_queue_head_t klog_wait;

/* /dev/kmsg. */
extern const struct file_operations kmsg_fops;

/* The first record after the last SYSLOG_ACTION_CLEAR, for SEEK_DATA. */
uint64_t syslog_clear_sequence(void);
