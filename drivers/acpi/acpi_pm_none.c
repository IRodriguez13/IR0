/* SPDX-License-Identifier: GPL-3.0-only */
/**
 * File: acpi_pm_none.c
 * Description: Power management of a machine without ACPI (devicetree boards,
 *              hosted): every request says there is none.
 */

#include <ir0/acpi_pm.h>
#include <ir0/errno.h>

int ir0_acpi_pm_init(void)
{
	return -ENODEV;
}

int ir0_acpi_pm_try_poweroff(void)
{
	return -ENODEV;
}

int ir0_acpi_pm_try_suspend(void)
{
	return -EINVAL;
}

