/* SPDX-License-Identifier: GPL-3.0-only */
/**
 * IR0 Kernel — Core system software
 * Copyright (C) 2026  Iván Rodriguez
 *
 * File: chacha20.c
 * Description: The ChaCha20 block function (RFC 8439).
 */

#include <ir0/crypto.h>

static uint32_t rol32(uint32_t v, unsigned int n)
{
	return (v << n) | (v >> (32 - n));
}

static void chacha_quarter(uint32_t *x, int a, int b, int c, int d)
{
	x[a] += x[b];
	x[d] = rol32(x[d] ^ x[a], 16);
	x[c] += x[d];
	x[b] = rol32(x[b] ^ x[c], 12);
	x[a] += x[b];
	x[d] = rol32(x[d] ^ x[a], 8);
	x[c] += x[d];
	x[b] = rol32(x[b] ^ x[c], 7);
}

void chacha_init(uint32_t state[CHACHA_STATE_WORDS],
		 const uint8_t key[CHACHA_KEY_SIZE])
{
	int i;

	/* "expand 32-byte k" */
	state[0] = 0x61707865U;
	state[1] = 0x3320646eU;
	state[2] = 0x79622d32U;
	state[3] = 0x6b206574U;
	for (i = 0; i < 8; i++)
		state[4 + i] = (uint32_t)key[4 * i] |
			       (uint32_t)key[4 * i + 1] << 8 |
			       (uint32_t)key[4 * i + 2] << 16 |
			       (uint32_t)key[4 * i + 3] << 24;
	for (i = 12; i < CHACHA_STATE_WORDS; i++)
		state[i] = 0;
}

void chacha20_block(uint32_t state[CHACHA_STATE_WORDS],
		    uint8_t out[CHACHA_BLOCK_SIZE])
{
	uint32_t x[CHACHA_STATE_WORDS];
	int i;

	for (i = 0; i < CHACHA_STATE_WORDS; i++)
		x[i] = state[i];
	for (i = 0; i < 10; i++)
	{
		chacha_quarter(x, 0, 4, 8, 12);
		chacha_quarter(x, 1, 5, 9, 13);
		chacha_quarter(x, 2, 6, 10, 14);
		chacha_quarter(x, 3, 7, 11, 15);
		chacha_quarter(x, 0, 5, 10, 15);
		chacha_quarter(x, 1, 6, 11, 12);
		chacha_quarter(x, 2, 7, 8, 13);
		chacha_quarter(x, 3, 4, 9, 14);
	}
	for (i = 0; i < CHACHA_STATE_WORDS; i++)
	{
		uint32_t v = x[i] + state[i];

		out[4 * i] = (uint8_t)v;
		out[4 * i + 1] = (uint8_t)(v >> 8);
		out[4 * i + 2] = (uint8_t)(v >> 16);
		out[4 * i + 3] = (uint8_t)(v >> 24);
	}
	state[12]++;
	memzero_explicit(x, sizeof(x));
}
