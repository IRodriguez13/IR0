/* SPDX-License-Identifier: GPL-3.0-only */
/**
 * IR0 Kernel — Rust panic enters the kernel panic path.
 */

#include <ir0/oops.h>
#include <ir0/rust_helpers.h>

void ir0_rust_panic(const char *msg)
{
	panic(msg ? msg : "rust panic");
}
