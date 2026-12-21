/* SPDX-License-Identifier: GPL-3.0-only */
/**
 * IR0 Kernel — What bluetooth.rs does for the file operations of
 * /dev/bluetooth/hci0. Each takes the controller lock and may sleep.
 */

#pragma once

#include <stddef.h>
#include <stdint.h>

int bt_open(void);
void bt_close(void);

/* 0, or -ETIMEDOUT when no controller answers. */
int bt_reset(void);
int bt_read_address(uint8_t address[6]);

/* @duration in units of 1.28 s; @max_responses 0 for no limit. */
int bt_inquiry_start(uint8_t duration, uint8_t max_responses);
int bt_inquiry_stop(void);

void bt_devices_clear(void);
int bt_devices_count(void);

/* The node as text: its state, and "reset", "scan" or "stop". */
int bt_status_show(char *buf, size_t len);
int bt_command(const char *buf, size_t len);
