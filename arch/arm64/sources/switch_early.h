/* SPDX-License-Identifier: GPL-3.0-only */
/**
 * IR0 Kernel — Core system software
 * Copyright (C) 2026  Iván Rodriguez
 *
 * File: switch_early.h
 * Description: Freestanding ARM64 EL1 cooperative CPU switch (F7h).
 */

#pragma once

#include <stdint.h>

/**
 * Callee-saved GPRs + SP + LR layout for arm64_cpu_switch (must match .S).
 */
struct arm64_cpu_ctx
{
	uint64_t x19;
	uint64_t x20;
	uint64_t x21;
	uint64_t x22;
	uint64_t x23;
	uint64_t x24;
	uint64_t x25;
	uint64_t x26;
	uint64_t x27;
	uint64_t x28;
	uint64_t x29;
	uint64_t x30;
	uint64_t sp;
};

struct task;

/**
 * Save @prev callee-saved state (skipped when @prev is NULL); restore @next
 * and return into @next's LR with x0 = @prev_task, so the resumed side gets
 * "last" (Linux cpu_switch_to). A first run starts in ret_from_fork_asm.
 */
struct task *arm64_cpu_switch(struct arm64_cpu_ctx *prev,
			      struct arm64_cpu_ctx *next,
			      struct task *prev_task);

/**
 * Activate @next_ttbr (if non-zero) via mm_activate, then arm64_cpu_switch.
 */
struct task *arm64_cpu_switch_mm(struct arm64_cpu_ctx *prev,
				 struct arm64_cpu_ctx *next,
				 struct task *prev_task, uint64_t next_ttbr);

/*
 * Kernel-to-kernel task switch (switch.c); @prev may be NULL on first entry.
 * Returns "last" when @prev runs again.
 */
struct task *switch_context_arm64(struct task *prev, struct task *next);
