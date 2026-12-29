/* SPDX-License-Identifier: GPL-3.0-only */
/**
 * IR0 Kernel — Core system software
 * Copyright (C) 2026 Iván Rodriguez
 *
 * File: oom.h
 * Description: Architecture-neutral out-of-memory selection policy.
 */

#pragma once

#include <stddef.h>
#include <stdint.h>

#define IR0_OOM_SCORE_ADJ_MIN (-1000)
#define IR0_OOM_SCORE_ADJ_MAX 1000

enum ir0_oom_candidate_flags
{
    IR0_OOM_CANDIDATE_USER = 1U << 0,
    IR0_OOM_CANDIDATE_ALIVE = 1U << 1,
    IR0_OOM_CANDIDATE_HAS_MM = 1U << 2,
    IR0_OOM_CANDIDATE_SKIP = 1U << 3,
    IR0_OOM_CANDIDATE_ORIGIN = 1U << 4
};

struct ir0_oom_candidate
{
    int32_t pid;
    uint32_t flags;
    uint64_t pages; /* resident, in swap and page tables (Linux oom_badness()) */
    int16_t score_adj;
};

uint64_t oom_candidate_badness(const struct ir0_oom_candidate *candidate,
                               uint64_t total_pages);

/*
 * Ordering primitive shared by the array selector and the kernel's streaming
 * registry walk. Returns non-zero when @candidate must replace @incumbent.
 * A NULL incumbent loses to any eligible candidate; ineligible candidates
 * never win. Ties break on the lowest PID so victim choice is reproducible.
 */
int oom_candidate_better(const struct ir0_oom_candidate *candidate,
                         const struct ir0_oom_candidate *incumbent,
                         uint64_t total_pages);
int oom_select_candidate(const struct ir0_oom_candidate *candidates,
                         size_t count, uint64_t total_pages,
                         size_t *selected_index);

struct process;

/*
 * Per-process Linux oom_score_adj tunable (-1000..1000). IR0_OOM_SCORE_ADJ_MIN
 * makes the process ineligible; values above the range are rejected. Going
 * below the process's oom_score_adj_min takes CAP_SYS_RESOURCE (-EACCES),
 * and a caller with it sets that floor (Linux __set_oom_adj()).
 */
int process_oom_score_adj_get(const struct process *process);
int process_oom_score_adj_set(struct process *process, int adjustment);

/*
 * Kernel integration (mm/reclaim/oom_kill.c). The policy above is pure and stays
 * host-testable; these entry points own candidate collection, victim
 * signalling and the OOM event counters.
 *
 * oom_handle_alloc_failure() is the allocator hook. It acts only for a user
 * task that may sleep. 0 means to try the allocation again: reclaim freed a
 * page, or there is a victim, whose memory is on its way (it may be @current,
 * which has SIGKILL pending then). Otherwise nobody is left to kill.
 */
int oom_handle_alloc_failure(struct process *current, const char *site);
uint64_t oom_kill_count(void);
/* The address space of a victim gave its frames back (Linux exit_oom_victim()). */
void exit_oom_victim(void);

/* Normalised Linux /proc/<pid>/oom_score (0..1000) from raw accounting. */
uint64_t oom_badness_score(uint64_t pages, int score_adj, uint64_t total_pages);
