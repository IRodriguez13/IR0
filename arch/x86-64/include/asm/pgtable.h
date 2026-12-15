/* SPDX-License-Identifier: GPL-3.0-only */
#pragma once
#include <asm-generic/pgtable.h>

#include <ir0/paging.h>

/*
 * Map every range ioremap() identity-mapped into @root: a user root builds
 * its own low half, where those mappings live. 0 or -ENOMEM.
 */
int ioremap_map_into(address_space_root_t root);
