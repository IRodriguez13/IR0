/**
 * IR0 Kernel — Core system software
 * Copyright (C) 2026  Iván Rodriguez
 *
 * This file is part of the IR0 Operating System.
 * Distributed under the terms of the GNU General Public License v3.0.
 * See the LICENSE file in the project root for full license information.
 *
 * File: sync_file.h
 * Description: Signaled sync_file fence fds for DRM EXECBUFFER FENCE_FD_*.
 */

/* SPDX-License-Identifier: GPL-3.0-only */

#pragma once

/*
 * Linux sync_file_create() + fd_install(), for a fence that is already
 * signaled. The fd is O_CLOEXEC. Returns the fd or -errno.
 */
int sync_file_install_signaled(const char *name);

/*
 * Linux sync_file_get_fence(): 0 when @fd is a sync_file, -EINVAL otherwise.
 * The fence is already signaled, so there is nothing to wait for.
 */
int sync_file_wait_fd(int fd);
