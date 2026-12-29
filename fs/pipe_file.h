/**
 * IR0 Kernel — Core system software
 * Copyright (C) 2026  Iván Rodriguez
 *
 * This file is part of the IR0 Operating System.
 * Distributed under the terms of the GNU General Public License v3.0.
 * See the LICENSE file in the project root for full license information.
 *
 * File: pipe_file.h
 * Description: Ends of a pipe as open files.
 */

/* SPDX-License-Identifier: GPL-3.0-only */

#pragma once

struct file;
struct pipe;

/*
 * An end of @pipe: the access mode of @flags is the side it is (O_RDWR, a
 * FIFO only, is both). It holds its side of the pipe until its release, and
 * none when this fails with ERR_PTR().
 */
struct file *pipe_file_alloc(struct pipe *pipe, int flags, const char *path);
