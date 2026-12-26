/* SPDX-License-Identifier: GPL-3.0-only */
/* The vDSO of the programs is arm64's, built for them. */

#include <ir0/vdso.h>
#include <stddef.h>
#include <stdint.h>

static const uint8_t vdso_so[] __attribute__((aligned(16))) = {
#include "vdso_blob.inc"
};

const uint8_t *vdso_blob_start(void)
{
	return vdso_so;
}

size_t vdso_blob_size(void)
{
	return sizeof(vdso_so);
}
