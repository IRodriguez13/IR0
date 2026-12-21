/* SPDX-License-Identifier: GPL-3.0-only */
/**
 * IR0 Kernel — Rust helper for the virt_to_phys() inline.
 */

#include <ir0/page.h>
#include <ir0/rust_helpers.h>

uintptr_t ir0_rust_virt_to_phys(const void *addr)
{
	return virt_to_phys(addr);
}
