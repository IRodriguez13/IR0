/* SPDX-License-Identifier: GPL-3.0-only */
/**
 * IR0 Kernel - A stand-in for the arm64 emulator, for tests only
 *
 * Copyright (C) 2026 Iván Rodriguez
 *
 * File: mini_a64.c
 * Description: NOT the emulator of the port. It knows the few instructions
 *              that tests/wasm/init.S uses, one at a time, without a TLB,
 *              and answers through the interface of kwemu/kw_emu.h, so that
 *              arch/wasm/guest.c can be tested without it. Everything else
 *              is an illegal instruction: no compiled program runs here.
 */

#include <kw_emu.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>

#define PAGE_MASK 0xFFFULL
#define USER_VA_BITS 48

enum
{
	PTE_V = 1,
	PTE_R = 2,
	PTE_W = 4,
	PTE_X = 8,
	PTE_U = 16,
	PTE_A = 64,
	PTE_D = 128,
};

#define N_FLAG (1U << 31)
#define Z_FLAG (1U << 30)
#define C_FLAG (1U << 29)
#define V_FLAG (1U << 28)

static uint32_t stop(struct kw_cpu *cpu, uint32_t kind, uint32_t access,
		     uint64_t addr, uint64_t insn)
{
	cpu->ev.kind = kind;
	cpu->ev.access = access;
	cpu->ev.addr = addr;
	cpu->ev.insn = insn;
	return kind;
}

/* Where the byte at @va is, or NULL: that access faults. */
static uint8_t *translate(const struct kw_cpu *cpu, uint64_t va, uint32_t access)
{
	static const uint64_t need[] = {
		[KW_ACCESS_READ] = PTE_V | PTE_U | PTE_A | PTE_R,
		[KW_ACCESS_WRITE] = PTE_V | PTE_U | PTE_A | PTE_W | PTE_D,
		[KW_ACCESS_EXEC] = PTE_V | PTE_U | PTE_A | PTE_X,
	};
	uint64_t table = cpu->pgd;
	uint64_t pte = 0;
	int shift;

	if (va >> USER_VA_BITS)
		return NULL;
	for (shift = 39; shift >= 12; shift -= 9)
	{
		pte = ((const uint64_t *)(cpu->phys_base + table))[(va >> shift) & 511];
		if (!(pte & PTE_V))
			return NULL;
		table = (pte >> 10 & ((1ULL << 44) - 1)) << 12;
	}
	if ((pte & need[access]) != need[access])
		return NULL;
	return (uint8_t *)(cpu->phys_base + table + (va & PAGE_MASK));
}

/* A load or store of @size bytes, that no test makes across two pages. */
static uint32_t transfer(struct kw_cpu *cpu, uint64_t *reg, uint64_t va,
			 unsigned int size, int load)
{
	uint8_t *at = translate(cpu, va, load ? KW_ACCESS_READ : KW_ACCESS_WRITE);

	if (!at || (va & PAGE_MASK) + size > PAGE_MASK + 1)
		return stop(cpu, KW_EV_FAULT,
			    load ? KW_ACCESS_READ : KW_ACCESS_WRITE, va, 0);
	if (load)
	{
		*reg = 0;
		memcpy(reg, at, size);
	}
	else
	{
		memcpy(at, reg, size);
	}
	return 0;
}

static uint64_t add_flags(struct kw_regs *r, uint64_t a, uint64_t b,
			  unsigned int carry, int is64)
{
	unsigned int top = is64 ? 63 : 31;
	uint64_t mask = is64 ? ~0ULL : 0xFFFFFFFFULL;
	uint64_t sum;

	a &= mask;
	b &= mask;
	sum = (a + b + carry) & mask;
	r->nzcv = (sum >> top & 1 ? N_FLAG : 0) | (sum ? 0 : Z_FLAG) |
		  (sum < a || (carry && sum == a) ? C_FLAG : 0) |
		  ((~(a ^ b) & (a ^ sum)) >> top & 1 ? V_FLAG : 0);
	return sum;
}

static int condition(const struct kw_regs *r, unsigned int cond)
{
	int n = !!(r->nzcv & N_FLAG);
	int z = !!(r->nzcv & Z_FLAG);
	int c = !!(r->nzcv & C_FLAG);
	int v = !!(r->nzcv & V_FLAG);
	const int holds[8] = { z, c, n, v, c && !z, n == v, n == v && !z, 1 };

	return holds[cond >> 1] ^ ((cond & 1) && cond != 15);
}

/* The bits @high to @low of @insn, as a signed number. */
static int64_t signed_field(uint32_t insn, unsigned int high, unsigned int low)
{
	return (int64_t)((uint64_t)insn << (63 - high)) >> (63 - high + low);
}

/* One instruction at pc: 0, or the event that stopped before or after it. */
static uint32_t step(struct kw_cpu *cpu, struct kw_regs *r)
{
	uint8_t *at = r->pc & 3 ? NULL : translate(cpu, r->pc, KW_ACCESS_EXEC);
	uint64_t next = r->pc + 4;
	uint64_t zero = 0;
	uint32_t insn;
	unsigned int rd;
	unsigned int rn;
	unsigned int rm;
	uint64_t mask;
	uint64_t result;
	uint32_t event;

	if (r->pc & 3)
		return stop(cpu, KW_EV_MISALIGNED, 0, r->pc, 0);
	if (!at)
		return stop(cpu, KW_EV_FAULT, KW_ACCESS_EXEC, r->pc, 0);
	memcpy(&insn, at, sizeof(insn));
	rd = insn & 31;
	rn = insn >> 5 & 31;
	rm = insn >> 16 & 31;
	mask = insn >> 31 ? ~0ULL : 0xFFFFFFFFULL;
/* Register 31 is zero in what follows, and SP where the case says so. */
#define X(n) ((n) == 31 ? 0 : r->x[n])
#define SET(n, v) do { if ((n) != 31) r->x[n] = (v) & mask; } while (0)

	if ((insn & 0xFFFFF01FU) == 0xD503201FU || /* nop, hints */
	    (insn & 0xFFFFF01FU) == 0xD503301FU)   /* barriers */
	{
		__atomic_thread_fence(__ATOMIC_SEQ_CST);
	}
	else if ((insn & 0x1F800000U) == 0x12800000U) /* movn, movz, movk */
	{
		unsigned int shift = (insn >> 21 & 3) * 16;
		uint64_t imm = (uint64_t)(insn >> 5 & 0xFFFF) << shift;

		switch (insn >> 29 & 3)
		{
		case 0:
			SET(rd, ~imm);
			break;
		case 2:
			SET(rd, imm);
			break;
		case 3:
			SET(rd, (X(rd) & ~(0xFFFFULL << shift)) | imm);
			break;
		default:
			return stop(cpu, KW_EV_ILLEGAL, 0, r->pc, insn);
		}
	}
	else if ((insn & 0x9F000000U) == 0x10000000U) /* adr */
	{
		mask = ~0ULL;
		SET(rd, r->pc + (uint64_t)((signed_field(insn, 23, 5) * 4) |
					   (insn >> 29 & 3)));
	}
	else if ((insn & 0x1F800000U) == 0x11000000U || /* add, sub: number */
		 (insn & 0x1FE00000U) == 0x0B000000U)	/* or register, lsl */
	{
		int number = !!(insn & 0x10000000U);
		int subtract = !!(insn & (1U << 30));
		int flags = !!(insn & (1U << 29));
		uint64_t a = number && rn == 31 ? r->sp : X(rn);
		uint64_t b = number ?
			(uint64_t)(insn >> 10 & 0xFFF) << (insn >> 22 & 1) * 12 :
			X(rm) << (insn >> 10 & 63);

		if (flags)
			result = add_flags(r, a, subtract ? ~b : b,
					   (unsigned int)subtract, insn >> 31);
		else
			result = (subtract ? a - b : a + b) & mask;
		if (rd == 31 && number && !flags)
			r->sp = result;
		else
			SET(rd, result);
	}
	else if ((insn & 0x1FE00000U) == 0x0A000000U) /* and, orr, eor, ands */
	{
		uint64_t b = X(rm) << (insn >> 10 & 63);

		switch (insn >> 29 & 3)
		{
		case 1:
			SET(rd, X(rn) | b);
			break;
		case 2:
			SET(rd, X(rn) ^ b);
			break;
		case 0:
			SET(rd, X(rn) & b);
			break;
		default:
			result = X(rn) & b & mask;
			(void)add_flags(r, result, 0, 0, insn >> 31);
			r->nzcv &= N_FLAG | Z_FLAG;
			SET(rd, result);
		}
	}
	else if ((insn & 0x3F800000U) == 0x39000000U) /* str, ldr: [xn, #n] */
	{
		unsigned int scale = insn >> 30;
		uint64_t va = (rn == 31 ? r->sp : r->x[rn]) +
			      ((uint64_t)(insn >> 10 & 0xFFF) << scale);

		zero = 0;
		event = transfer(cpu, rd == 31 ? &zero : &r->x[rd], va,
				 1U << scale, insn >> 22 & 1);
		if (event)
			return event;
	}
	else if ((insn & 0xBF000000U) == 0x18000000U) /* ldr: from the text */
	{
		event = transfer(cpu, rd == 31 ? &zero : &r->x[rd],
				 r->pc + (uint64_t)(signed_field(insn, 23, 5) * 4),
				 insn >> 30 ? 8 : 4, 1);
		if (event)
			return event;
	}
	else if ((insn & 0x7C000000U) == 0x14000000U) /* b, bl */
	{
		if (insn >> 31)
			r->x[30] = next;
		next = r->pc + (uint64_t)(signed_field(insn, 25, 0) * 4);
	}
	else if ((insn & 0xFF000010U) == 0x54000000U) /* b.cond */
	{
		if (condition(r, insn & 15))
			next = r->pc + (uint64_t)(signed_field(insn, 23, 5) * 4);
	}
	else if ((insn & 0x7E000000U) == 0x34000000U) /* cbz, cbnz */
	{
		if (((X(rd) & mask) != 0) == (insn >> 24 & 1))
			next = r->pc + (uint64_t)(signed_field(insn, 23, 5) * 4);
	}
	else if ((insn & 0xFF9FFC1FU) == 0xD61F0000U) /* br, blr, ret */
	{
		uint64_t target = X(rn);

		if ((insn >> 21 & 3) == 1)
			r->x[30] = next;
		next = target;
	}
	else if ((insn & 0xFFFFFFE0U) == 0xD53BD040U) /* mrs tpidr_el0 */
	{
		SET(rd, r->tpidr_el0);
	}
	else if ((insn & 0xFFFFFFE0U) == 0xD51BD040U) /* msr tpidr_el0 */
	{
		r->tpidr_el0 = X(rd);
	}
	else if ((insn & 0xFFFFFC00U) == 0x4E080C00U) /* dup vd.2d, xn */
	{
		r->v[rd][0] = X(rn);
		r->v[rd][1] = X(rn);
	}
	else if ((insn & 0xFFFFFC00U) == 0x4E183C00U) /* mov xd, vn.d[1] */
	{
		mask = ~0ULL;
		SET(rd, r->v[rn][1]);
	}
	else if ((insn & 0xFFE0001FU) == 0xD4000001U) /* svc */
	{
		r->pc = next;
		return stop(cpu, KW_EV_SYSCALL, 0, 0, insn);
	}
	else if ((insn & 0xFFE0001FU) == 0xD4200000U) /* brk */
	{
		return stop(cpu, KW_EV_BREAKPOINT, 0, r->pc, insn);
	}
	else
	{
		return stop(cpu, KW_EV_ILLEGAL, 0, r->pc, insn);
	}
	r->pc = next;
	return 0;
#undef X
#undef SET
}

uint32_t kw_run(struct kw_cpu *cpu, struct kw_regs *regs)
{
	for (;;)
	{
		uint32_t event;

		if (cpu->irq_pending &&
		    __atomic_load_n(cpu->irq_pending, __ATOMIC_ACQUIRE))
			return stop(cpu, KW_EV_INTERRUPT, 0, 0, 0);
		if (!cpu->budget)
			return stop(cpu, KW_EV_BUDGET, 0, 0, 0);
		event = step(cpu, regs);
		if (event && event != KW_EV_SYSCALL)
			return event;
		cpu->budget--;
		cpu->icount++;
		if (event)
			return event;
	}
}

void kw_cpu_init(struct kw_cpu *cpu, uint64_t size)
{
	(void)size;
	memset(cpu, 0, sizeof(*cpu));
}

void kw_set_pgd(struct kw_cpu *cpu, uint64_t pgd)
{
	cpu->pgd = pgd;
}

/* It keeps no translation. */
void kw_flush_tlb_all(struct kw_cpu *cpu)
{
	(void)cpu;
}

void kw_flush_tlb_range(struct kw_cpu *cpu, uint64_t start, uint64_t end)
{
	(void)cpu;
	(void)start;
	(void)end;
}

void kw_clear_reservation(struct kw_cpu *cpu)
{
	(void)cpu;
}

uint64_t kw_isa_supported(void)
{
	return 0;
}

uint64_t kw_set_isa(struct kw_cpu *cpu, uint64_t isa)
{
	(void)cpu;
	(void)isa;
	return 0;
}
