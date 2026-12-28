/**
 * IR0 Kernel — Core system software
 * Copyright (C) 2026  Iván Rodriguez
 *
 * File: acpi_pm.h
 * Description: Facade — ACPI FADT PM1a/b poweroff + DSDT _S5_/_S3_ SLP_TYP.
 */

/* SPDX-License-Identifier: GPL-3.0-only */

#pragma once

#include <stdint.h>

/*
 * The ACPI table whose 4-byte signature is @sig ("FACP", "APIC", ...),
 * header first and its whole length mapped; NULL when the firmware has
 * none (Linux acpi_get_table()).
 */
const void *acpi_table_find(const char *sig);

/**
 * Discover FADT, cache PM1a/PM1b, and optionally parse DSDT _S5_/_S3_.
 * Safe to call more than once; returns 0 if PM1a is known.
 */
int ir0_acpi_pm_init(void);

/**
 * Attempt ACPI S5 soft-off via PM1a_CNT ((SLP_TYP<<10)|SLP_EN).
 * Prints ACPI_S5_OK at init when _S5_ is found; ACPI_S5_POWEROFF +
 * ACPI_PM1A_POWEROFF before the I/O write when using parsed typ.
 * Does not return on success (hardware/QEMU should power off).
 */
int ir0_acpi_pm_try_poweroff(void);

/*
 * Write the FADT's reset register (Linux acpi_reboot()). It returns when the
 * firmware has none, or when the machine is slow to obey.
 */
void acpi_reboot(void);

/**
 * Attempt ACPI S3 suspend via PM1a_CNT with parsed _S3_ SLP_TYP.
 * Prints SYSTEM_S3_ENTER before the write; SYSTEM_S3_RESUME_OK when
 * execution continues (QEMU soft path or post-wakeup). Returns 0.
 */
int ir0_acpi_pm_try_suspend(void);

/** Non-zero if DSDT _S3_ SLP_TYP was parsed. */
