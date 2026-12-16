/* SPDX-License-Identifier: GPL-3.0-only */
/**
 * IR0 Kernel — Core system software
 * Copyright (C) 2026  Iván Rodriguez
 *
 * File: blake2s.c
 * Description: The BLAKE2s hash (RFC 7693), 32-byte digest, optional key.
 */

#include <ir0/crypto.h>
#include <string.h>

static const uint32_t blake2s_iv[8] = {
	0x6a09e667U, 0xbb67ae85U, 0x3c6ef372U, 0xa54ff53aU,
	0x510e527fU, 0x9b05688cU, 0x1f83d9abU, 0x5be0cd19U,
};

static const uint8_t blake2s_sigma[10][16] = {
	{ 0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15 },
	{ 14, 10, 4, 8, 9, 15, 13, 6, 1, 12, 0, 2, 11, 7, 5, 3 },
	{ 11, 8, 12, 0, 5, 2, 15, 13, 10, 14, 3, 6, 7, 1, 9, 4 },
	{ 7, 9, 3, 1, 13, 12, 11, 14, 2, 6, 5, 10, 4, 0, 15, 8 },
	{ 9, 0, 5, 7, 2, 4, 10, 15, 14, 1, 11, 12, 6, 8, 3, 13 },
	{ 2, 12, 6, 10, 0, 11, 8, 3, 4, 13, 7, 5, 15, 14, 1, 9 },
	{ 12, 5, 1, 15, 14, 13, 4, 10, 0, 7, 6, 3, 9, 2, 8, 11 },
	{ 13, 11, 7, 14, 12, 1, 3, 9, 5, 0, 15, 4, 8, 6, 2, 10 },
	{ 6, 15, 14, 9, 11, 3, 0, 8, 12, 2, 13, 7, 1, 4, 10, 5 },
	{ 10, 2, 8, 4, 7, 6, 1, 5, 15, 11, 9, 14, 3, 12, 13, 0 },
};

void memzero_explicit(void *p, size_t len)
{
	volatile uint8_t *b = p;

	while (len--)
		*b++ = 0;
}

static uint32_t ror32(uint32_t v, unsigned int n)
{
	return (v >> n) | (v << (32 - n));
}

static void blake2s_mix(uint32_t *v, int a, int b, int c, int d,
			uint32_t x, uint32_t y)
{
	v[a] += v[b] + x;
	v[d] = ror32(v[d] ^ v[a], 16);
	v[c] += v[d];
	v[b] = ror32(v[b] ^ v[c], 12);
	v[a] += v[b] + y;
	v[d] = ror32(v[d] ^ v[a], 8);
	v[c] += v[d];
	v[b] = ror32(v[b] ^ v[c], 7);
}

static void blake2s_compress(struct blake2s_state *s, const uint8_t *block,
			     int last)
{
	uint32_t m[16];
	uint32_t v[16];
	int i;

	for (i = 0; i < 16; i++)
		m[i] = (uint32_t)block[4 * i] |
		       (uint32_t)block[4 * i + 1] << 8 |
		       (uint32_t)block[4 * i + 2] << 16 |
		       (uint32_t)block[4 * i + 3] << 24;
	for (i = 0; i < 8; i++)
	{
		v[i] = s->h[i];
		v[i + 8] = blake2s_iv[i];
	}
	v[12] ^= (uint32_t)s->count;
	v[13] ^= (uint32_t)(s->count >> 32);
	if (last)
		v[14] = ~v[14];

	for (i = 0; i < 10; i++)
	{
		const uint8_t *r = blake2s_sigma[i];

		blake2s_mix(v, 0, 4, 8, 12, m[r[0]], m[r[1]]);
		blake2s_mix(v, 1, 5, 9, 13, m[r[2]], m[r[3]]);
		blake2s_mix(v, 2, 6, 10, 14, m[r[4]], m[r[5]]);
		blake2s_mix(v, 3, 7, 11, 15, m[r[6]], m[r[7]]);
		blake2s_mix(v, 0, 5, 10, 15, m[r[8]], m[r[9]]);
		blake2s_mix(v, 1, 6, 11, 12, m[r[10]], m[r[11]]);
		blake2s_mix(v, 2, 7, 8, 13, m[r[12]], m[r[13]]);
		blake2s_mix(v, 3, 4, 9, 14, m[r[14]], m[r[15]]);
	}
	for (i = 0; i < 8; i++)
		s->h[i] ^= v[i] ^ v[i + 8];
	memzero_explicit(m, sizeof(m));
	memzero_explicit(v, sizeof(v));
}

void blake2s_init(struct blake2s_state *state, const void *key, size_t keylen)
{
	memcpy(state->h, blake2s_iv, sizeof(state->h));
	state->h[0] ^= 0x01010000U ^ ((uint32_t)keylen << 8) ^ BLAKE2S_HASH_SIZE;
	state->count = 0;
	state->buflen = 0;
	memset(state->buf, 0, sizeof(state->buf));
	if (keylen)
	{
		/* The key is a first block of its own, padded with zeroes. */
		memcpy(state->buf, key, keylen);
		state->buflen = BLAKE2S_BLOCK_SIZE;
	}
}

void blake2s_update(struct blake2s_state *state, const void *in, size_t len)
{
	const uint8_t *p = in;

	while (len)
	{
		size_t room = BLAKE2S_BLOCK_SIZE - state->buflen;
		size_t n = len < room ? len : room;

		/* A full block waits: the last one is hashed as the last. */
		if (room == 0)
		{
			state->count += BLAKE2S_BLOCK_SIZE;
			blake2s_compress(state, state->buf, 0);
			state->buflen = 0;
			continue;
		}
		memcpy(state->buf + state->buflen, p, n);
		state->buflen += n;
		p += n;
		len -= n;
	}
}

void blake2s_final(struct blake2s_state *state, uint8_t out[BLAKE2S_HASH_SIZE])
{
	int i;

	state->count += state->buflen;
	memset(state->buf + state->buflen, 0,
	       BLAKE2S_BLOCK_SIZE - state->buflen);
	blake2s_compress(state, state->buf, 1);
	for (i = 0; i < BLAKE2S_HASH_SIZE; i++)
		out[i] = (uint8_t)(state->h[i / 4] >> (8 * (i % 4)));
	memzero_explicit(state, sizeof(*state));
}
