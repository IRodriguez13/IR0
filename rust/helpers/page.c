/* SPDX-License-Identifier: GPL-3.0-only */
/**
 * IR0 Kernel — Rust helper for the virt_to_phys() and phys_to_virt() inlines.
 */

#include <ir0/page.h>
#include <ir0/rust_helpers.h>

uintptr_t ir0_rust_virt_to_phys(const void *addr)
{
	return virt_to_phys(addr);
}

void *ir0_rust_phys_to_virt(uintptr_t phys)
{
	return phys_to_virt(phys);
}
