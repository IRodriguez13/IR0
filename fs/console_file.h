/**
 * IR0 Kernel — Core system software
 * Copyright (C) 2026  Iván Rodriguez
 *
 * This file is part of the IR0 Operating System.
 * Distributed under the terms of the GNU General Public License v3.0.
 * See the LICENSE file in the project root for full license information.
 *
 * File: console_file.h
 * Description: The boot console as an open file.
 */

/* SPDX-License-Identifier: GPL-3.0-only */

#pragma once

struct file;

/*
 * The console before init opens a terminal of its own: descriptors 0, 1 and
 * 2 of a task the kernel starts. @stderr_color writes in the error colour.
 */
struct file *console_file_open(int stderr_color);
