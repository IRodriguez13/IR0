/* SPDX-License-Identifier: GPL-3.0-only */

#pragma once

/* WebAssembly keeps its return addresses to itself. */
#define _RET_IP_ ((void *)0)

#include <asm-generic/processor.h>
