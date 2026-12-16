/* SPDX-License-Identifier: GPL-3.0-only */
/**
 * IR0 Kernel — Core system software
 * Copyright (C) 2026  Iván Rodriguez
 *
 * File: test_crypto.c
 * Description: ChaCha20 and BLAKE2s against published vectors.
 */

#include "test_harness.h"
#include <ir0/crypto.h>
#include <stdio.h>
#include <string.h>

static int hex_is(const uint8_t *got, const char *want)
{
	char text[2 * CHACHA_BLOCK_SIZE + 1];
	size_t n = strlen(want) / 2;
	size_t i;

	for (i = 0; i < n; i++)
		snprintf(text + 2 * i, 3, "%02x", got[i]);
	return strcmp(text, want) == 0;
}

/* RFC 8439 appendix A.1, vectors 1 and 2: zero key, counters 0 and 1. */
void test_chacha20_vectors(void)
{
	uint32_t state[CHACHA_STATE_WORDS];
	uint8_t key[CHACHA_KEY_SIZE] = { 0 };
	uint8_t out[CHACHA_BLOCK_SIZE];

	TEST_BEGIN("chacha20_vectors");
	chacha_init(state, key);
	chacha20_block(state, out);
	ASSERT(hex_is(out, "76b8e0ada0f13d90405d6ae55386bd28"
			   "bdd219b8a08ded1aa836efcc8b770dc7"
			   "da41597c5157488d7724e03fb8d84a37"
			   "6a43b8f41518a11cc387b669b2ee6586"));
	chacha20_block(state, out);
	ASSERT(hex_is(out, "9f07e7be5551387a98ba977c732d080d"
			   "cb0f29a048e3656912c6533e32ee7aed"
			   "29b721769ce64e43d57133b074d839d5"
			   "31ed1f28510afb45ace10a1f4b794d6f"));
	TEST_END();
}

/* RFC 7693 appendix B, and two made with Python's hashlib. */
void test_blake2s_vectors(void)
{
	struct blake2s_state s;
	uint8_t data[200];
	uint8_t out[BLAKE2S_HASH_SIZE];
	size_t i;

	TEST_BEGIN("blake2s_vectors");
	for (i = 0; i < sizeof(data); i++)
		data[i] = (uint8_t)i;

	blake2s_init(&s, NULL, 0);
	blake2s_update(&s, "abc", 3);
	blake2s_final(&s, out);
	ASSERT(hex_is(out, "508c5e8c327c14e2e1a72ba34eeb452f"
			   "37458b209ed63a294d999b4c86675982"));

	/* Keyed, over more than one block, in uneven pieces. */
	blake2s_init(&s, data, BLAKE2S_KEY_SIZE);
	blake2s_update(&s, data, 1);
	blake2s_update(&s, data + 1, 63);
	blake2s_update(&s, data + 64, 136);
	blake2s_final(&s, out);
	ASSERT(hex_is(out, "13c88480a5d00d6c8c7ad2110d76a82d"
			   "9b70f4fa6696d4e5dd42a066dcaf9920"));

	/* Exactly one block: it is also the last. */
	memset(data, 0, sizeof(data));
	blake2s_init(&s, NULL, 0);
	blake2s_update(&s, data, BLAKE2S_BLOCK_SIZE);
	blake2s_final(&s, out);
	ASSERT(hex_is(out, "ae09db7cd54f42b490ef09b6bc541af6"
			   "88e4959bb8c53f359a6f56e38ab454a3"));
	TEST_END();
}
