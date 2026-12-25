/* SPDX-License-Identifier: GPL-3.0-only */

#include "test_harness.h"
#include <ir0/utsname.h>
#include <stddef.h>
#include <string.h>

void test_utsname_linux_abi(void)
{
	struct utsname value;

	TEST_BEGIN("utsname Linux ABI");
	ASSERT(sizeof(value) == 390);
	ASSERT(offsetof(struct utsname, machine) == 260);
	ASSERT(offsetof(struct utsname, domainname) == 325);
	ir0_utsname_init(&value, "Linux", "node", "release", "version", "aarch64",
			 "(none)");
	ASSERT(value.sysname[0] == 'L' && value.sysname[4] == 'x' && value.sysname[5] == '\0');
	ASSERT(value.machine[0] == 'a');
	ASSERT(strcmp(value.domainname, "(none)") == 0);
	ASSERT(value.sysname[64] == '\0' && value.machine[64] == '\0');
	TEST_END();
}
