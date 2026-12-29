/* SPDX-License-Identifier: GPL-3.0-only */
/**
 * IR0 Kernel — Core system software
 * Copyright (C) 2026  Iván Rodriguez
 *
 * File: irqflags.h
 * Description: irq_save() of an ISA that keeps the interrupt state in memory.
 */

#pragma once

unsigned long irq_save(void);
void irq_restore(unsigned long flags);
