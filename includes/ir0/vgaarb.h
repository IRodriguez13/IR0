/* SPDX-License-Identifier: GPL-3.0-only */
/**
 * IR0 Kernel — Core system software
 * Copyright (C) 2026  Iván Rodriguez
 *
 * File: vgaarb.h
 * Description: The VGA arbiter (Linux include/linux/vgaarb.h).
 */

#pragma once

/*
 * vga_arb_device_init - Record the VGA functions the PCI scan found and
 * register /dev/vga_arbiter (Linux vga_arb_device_init()). Runs after
 * pci_init(), before the display drivers.
 */
int vga_arb_device_init(void);
