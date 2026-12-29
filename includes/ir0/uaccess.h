/* SPDX-License-Identifier: GPL-3.0-only */
/**
 * IR0 Kernel — Core system software
 * Copyright (C) 2026  Iván Rodriguez
 *
 * File: uaccess.h
 * Description: raw_copy_to_user() and its kin, of each ISA: they do not check
 *              the address, and stop at the first page that does not allow it.
 *              Everything but mm/uaccess/ calls <ir0/copy_user.h>.
 */

#pragma once

#include <asm/uaccess.h>
