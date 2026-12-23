/* SPDX-License-Identifier: GPL-3.0-only */
#pragma once

#include <stdint.h>

/* 1 when @irq is an MSI IRQ msi_irq_alloc() handed out. */
int x86_msi_irq_owned(uint32_t irq);
