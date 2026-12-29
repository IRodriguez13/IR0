/* SPDX-License-Identifier: GPL-3.0-only */
/**
 * IR0 Kernel - Core system software
 * Copyright (C) 2026  Iván Rodriguez
 *
 * File: heartfs.h
 * Description: /heart at boot.
 */

#ifndef _IR0_HEARTFS_H
#define _IR0_HEARTFS_H

/* Mount /heart, with the /heart/dennis of the root filesystem, if any, in it. */
int heartfs_mount(void);

#endif /* _IR0_HEARTFS_H */
