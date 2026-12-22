/* SPDX-License-Identifier: GPL-3.0-only */
#pragma once
#include <asm-generic/elf.h>

/*
 * Where an ET_DYN program (PIE) is loaded: Linux x86_64 ELF_ET_DYN_BASE,
 * two thirds of the 47-bit user VA, page aligned.
 */
#define IR0_ARCH_ELF_ET_DYN_BASE 0x0000555555554000ULL
