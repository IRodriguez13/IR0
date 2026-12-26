/* SPDX-License-Identifier: GPL-3.0-only */
/**
 * IR0 Kernel — USB host facade when CONFIG_ENABLE_USB_HOST is off.
 *
 * The enabled path is drivers/usb/usb_host.rs. This file stays C so the
 * host test can compile the disabled path without rustc.
 */

#include <ir0/usb_host.h>
#include <ir0/errno.h>
#include <stddef.h>

int ir0_usb_host_init(void)
{
	return 0;
}

int ir0_usb_host_controller_count(void)
{
	return 0;
}
