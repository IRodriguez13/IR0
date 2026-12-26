/* SPDX-License-Identifier: GPL-3.0-only */

#pragma once

/* Who called this function, as the compiler knows it (Linux _RET_IP_). */
#define _RET_IP_ __builtin_return_address(0)
