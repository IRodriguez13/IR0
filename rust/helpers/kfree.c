/* SPDX-License-Identifier: GPL-3.0-only */
/**
 * IR0 Kernel — Rust helper for the kfree() macro.
 */

#include <ir0/kmem.h>
#include <ir0/rust_helpers.h>

void ir0_rust_kfree(void *ptr)
{
	__kfree_checked(ptr, "rust", 0, "rust");
}
