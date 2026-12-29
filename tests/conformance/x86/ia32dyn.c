/* SPDX-License-Identifier: GPL-3.0-only */
/*
 * An i386 program of no fixed address, for cases_x86_ia32.c. Linked as a
 * library it is the interpreter of the same code linked as a program: it
 * checks what it was told and jumps to the program, which exits with 0.
 */

#include <stdint.h>
#include <asm/unistd_32.h>
#include <linux/auxvec.h>
#include <linux/elf.h>

#define TASK_SIZE 0xffffe000U

/* Where the linker put the start of this image: its bias, at run time. */
extern const Elf32_Ehdr __ehdr_start __attribute__((visibility("hidden")));

/* The same stack for start_c() and, from there, for the program. */
__asm__(".text\n"
	".globl _start\n"
	".hidden _start\n"
	".hidden start_c\n"
	"_start:\n"
	"	mov %esp, %esi\n"
	"	and $-16, %esp\n"
	"	sub $12, %esp\n"
	"	push %esi\n"
	"	call start_c\n"
	"	mov %esi, %esp\n"
	"	jmp *%eax\n");

static __attribute__((noreturn)) void quit(int code)
{
	for (;;)
		__asm__ volatile("int $0x80"
				 : : "a"(__NR_exit_group), "b"(code));
}

__attribute__((used)) uint32_t start_c(const uint32_t *sp);

uint32_t start_c(const uint32_t *sp)
{
	const uint32_t *aux = sp + 1 + sp[0] + 1;
	uint32_t self = (uint32_t)&__ehdr_start;
	uint32_t base = 0;
	uint32_t entry = 0;
	uint32_t phdr = 0;

	while (*aux++)
		;
	for (; aux[0] != AT_NULL; aux += 2)
	{
		if (aux[0] == AT_BASE)
			base = aux[1];
		else if (aux[0] == AT_ENTRY)
			entry = aux[1];
		else if (aux[0] == AT_PHDR)
			phdr = aux[1];
	}
	if (self == 0 || self >= TASK_SIZE || entry == 0 || phdr == 0)
		quit(2);
	if (base == self)
		return entry;
	if (entry != self + __ehdr_start.e_entry ||
	    phdr != self + __ehdr_start.e_phoff)
		quit(3);
	quit(0);
}
