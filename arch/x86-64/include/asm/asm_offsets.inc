; SPDX-License-Identifier: GPL-3.0-only
; File: asm_offsets.inc
; Description: NASM mirror of asm/asm_offsets.h — do not edit numbers alone.
; Verified by scripts/architecture_guard.py against asm_offsets.h and _Static_assert.

%define PROC_FS_BASE_OFFSET 0x580
%define TASK_ARCH_RIP_OFFSET 0x80
%define TASK_ARCH_CR3_OFFSET 0xB0
%define TASK_ARCH_SS_OFFSET  0x9A
%define TASK_ARCH_USER_GS_BASE_OFFSET 0x500
