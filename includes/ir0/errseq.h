/* SPDX-License-Identifier: GPL-3.0-only */
/**
 * IR0 Kernel — Core system software
 * Copyright (C) 2026  Iván Rodriguez
 *
 * File: errseq.h
 * Description: An error that each of its watchers hears of once (Linux errseq_t).
 */

#pragma once

#include <stdint.h>

/*
 * The last error of something, such as writing a file back, with a counter.
 * Who wants to know of the errors from now on keeps a sample; a check against
 * it tells an error once, and moves the sample on. 0: no error yet.
 */
typedef uint32_t errseq_t;

/* @err, a -errno, happened. */
void errseq_set(errseq_t *eseq, int err);
/* What to keep: an error that nobody was told of yet counts as to come. */
errseq_t errseq_sample(const errseq_t *eseq);
/* The error since *@since, or 0. Who shares @since holds a lock for it. */
int errseq_check_and_advance(errseq_t *eseq, errseq_t *since);
