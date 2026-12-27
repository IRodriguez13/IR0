/* SPDX-License-Identifier: GPL-3.0-only */
/**
 * IR0 Kernel — Core system software
 * Copyright (C) 2026  Iván Rodriguez
 *
 * File: audio_drivers_pc.c
 * Description: ISA audio drivers of the PC platform, in probe order.
 */

#include "audio_drivers.h"

#include <stddef.h>

const struct audio_driver *const audio_drivers[] = {
	&sb16_driver,
	&adlib_driver,
	NULL,
};
