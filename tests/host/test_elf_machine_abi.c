/* SPDX-License-Identifier: GPL-3.0-only */

#include "test_harness.h"
#include <stdint.h>

int x86_test_elf_machine_supported(uint16_t machine);
int arm64_test_elf_machine_supported(uint16_t machine);

/* Each build runs the programs of its own ISA only (EM_X86_64, EM_AARCH64). */
void test_elf_machine_abi(void)
{
	TEST_BEGIN("elf_machine_abi");
	ASSERT(x86_test_elf_machine_supported(62));
	ASSERT(!x86_test_elf_machine_supported(183));
	ASSERT(arm64_test_elf_machine_supported(183));
	ASSERT(!arm64_test_elf_machine_supported(62));
	TEST_END();
}
