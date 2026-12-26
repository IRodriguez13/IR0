/* SPDX-License-Identifier: GPL-3.0-only */
/**
 * IR0 Kernel - WebAssembly: the number of this image
 *
 * Copyright (C) 2026 Iván Rodriguez
 *
 * File: build_number.c
 * Description: The linker of an ELF kernel gives the number as the address
 *              of a symbol; wasm-ld has no --defsym. It has --wrap: uname's
 *              version is made as always and its number is put here. This
 *              file is compiled for each link.
 */

#include <ir0/utsname.h>
#include <stddef.h>
#include <string.h>

/* What kernel/sys/utsname.c takes the address of. */
char ir0_build_number[1];

/* Of the linker: X() for its callers is __wrap_X(), and X() is __real_X(). */
extern __typeof__(ir0_utsname_fill_version) __real_ir0_utsname_fill_version;
extern __typeof__(ir0_utsname_fill_version) __wrap_ir0_utsname_fill_version;

/* "#<address> IR0 ..." to "#<number> IR0 ...". */
void __wrap_ir0_utsname_fill_version(char *dst, size_t n)
{
	char made[_UTSNAME_LENGTH + sizeof("18446744073709551615")];
	const char *rest;

	if (!dst || n == 0)
		return;
	__real_ir0_utsname_fill_version(made, sizeof(made));
	rest = strchr(made, ' ');
	snprintf(dst, n, "#%s%s", IR0_BUILD_NUMBER_STRING, rest ? rest : "");
	dst[n - 1] = '\0';
}
