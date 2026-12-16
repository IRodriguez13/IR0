/* SPDX-License-Identifier: GPL-3.0-only */
/**
 * IR0 Kernel — Core system software
 * Copyright (C) 2026  Iván Rodriguez
 *
 * File: crypto.h
 * Description: ChaCha20 (RFC 8439) and BLAKE2s (RFC 7693).
 */

#pragma once

#include <stddef.h>
#include <stdint.h>

#define CHACHA_KEY_SIZE		32
#define CHACHA_BLOCK_SIZE	64
#define CHACHA_STATE_WORDS	16

#define BLAKE2S_HASH_SIZE	32
#define BLAKE2S_KEY_SIZE	32
#define BLAKE2S_BLOCK_SIZE	64

struct blake2s_state
{
	uint32_t h[8];
	uint64_t count;			/* bytes hashed */
	uint8_t buf[BLAKE2S_BLOCK_SIZE];
	size_t buflen;
};

/* @state: the constants and @key; block counter and nonce zero. */
void chacha_init(uint32_t state[CHACHA_STATE_WORDS],
		 const uint8_t key[CHACHA_KEY_SIZE]);

/* Write one block of the key stream and advance the block counter. */
void chacha20_block(uint32_t state[CHACHA_STATE_WORDS],
		    uint8_t out[CHACHA_BLOCK_SIZE]);

/* A hash of BLAKE2S_HASH_SIZE bytes; @key may be NULL with @keylen 0. */
void blake2s_init(struct blake2s_state *state, const void *key, size_t keylen);
void blake2s_update(struct blake2s_state *state, const void *in, size_t len);
void blake2s_final(struct blake2s_state *state, uint8_t out[BLAKE2S_HASH_SIZE]);

/* Clear a secret; the compiler may not drop it as a dead store. */
void memzero_explicit(void *p, size_t len);
