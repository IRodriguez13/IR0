/* SPDX-License-Identifier: GPL-3.0-only */
/*
 * The conformance suite, in run order: the cases of this directory, then
 * the green Linux ABI groups of tests/selftests/kernel (linux_abi_<group>.c
 * and its case list). Make a group part of the suite with one line here;
 * scripts/make/selftest.mk takes its single-group targets from this list.
 */

/* No include guard: conf.h and conformance.c expand it with CONF_CASE. */

#include "cases.h"
#include "linux_abi_sock.h"
#include "linux_abi_mm.h"
#include "linux_abi_fs.h"
#include "linux_abi_signals.h"
#include "linux_abi_uaccess.h"
#include "linux_abi_kexec.h"
#include "linux_abi_tty.h"
#include "linux_abi_sigframe.h"
#include "linux_abi_sleep.h"
#include "linux_abi_futex.h"
#include "linux_abi_input.h"
#include "linux_abi_ltp.h"
#include "linux_abi_limits.h"
