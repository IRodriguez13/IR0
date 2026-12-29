/* SPDX-License-Identifier: GPL-3.0-only */

#pragma once

/*
 * Aligned words only: memcpy() also reaches device memory, a framebuffer for
 * one, where an unaligned access is a fault.
 */
#include <asm-generic/string.h>
