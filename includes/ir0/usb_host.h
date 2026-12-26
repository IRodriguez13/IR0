/* SPDX-License-Identifier: GPL-3.0-only */
/**
 * IR0 Kernel — USB host facade.
 */

#pragma once

#include <stddef.h>
#include <stdint.h>

/*
 * Start the xHCI controllers, with what is plugged in: /sys/bus/usb and
 * /dev/bus/usb follow what comes and goes from then on. 0 or -errno.
 */
int ir0_usb_host_init(void);
/* The USB controllers of every kind on PCI. */
int ir0_usb_host_controller_count(void);
