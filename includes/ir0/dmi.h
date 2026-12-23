/* SPDX-License-Identifier: GPL-3.0-only */
/**
 * IR0 Kernel — Core system software
 * Copyright (C) 2026  Iván Rodriguez
 *
 * File: dmi.h
 * Description: The firmware's SMBIOS (DMI) tables in /sys.
 */

#pragma once

/* /sys/firmware/dmi and /sys/class/dmi/id, if the boot snapshot found SMBIOS. */
int dmi_init(void);
