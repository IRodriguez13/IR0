/**
 * IR0 Kernel — Core system software
 * Copyright (C) 2026  Iván Rodriguez
 *
 * File: cmdline.h
 * Description: Boot cmdline parser for root=, ir0.loglevel=, ir0.trace= and boot flags.
 */

/* SPDX-License-Identifier: GPL-3.0-only */

#pragma once

/*
 * Apply Kconfig LOG_PROFILE_* default, then override from Multiboot cmdline
 * (flags bit 2 / cmdline pointer). Safe before serial is up — only mutates
 * klog profile/level/trace mask and boot feature flags (e.g. TTY smoke tags).
 */
void ir0_cmdline_apply_log_profile(void);

/*
 * Root block device for early_lookup_bdev(): <name> of the boot parameter
 * "root=/dev/<name>", or "PARTUUID=<uuid>" of that one (Linux semantics),
 * else CONFIG_ROOT_BLOCK_DEVICE. Never NULL.
 */
const char *ir0_cmdline_root_device(void);

/* ip=dhcp (Linux Documentation/admin-guide/nfs/nfsroot.rst). */
int ir0_cmdline_ip_dhcp(void);

/* Non-zero when Multiboot cmdline contains ir0.tty_smoke=1 (QEMU smokes only). */
int ir0_cmdline_tty_smoke_enabled(void);
