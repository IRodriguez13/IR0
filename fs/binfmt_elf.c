/**
 * IR0 Kernel — Core system software
 * Copyright (C) 2025  Iván Rodriguez
 *
 * This file is part of the IR0 Operating System.
 * Distributed under the terms of the GNU General Public License v3.0.
 * See the LICENSE file in the project root for full license information.
 *
 * File: binfmt_elf.c
 * Description: ELF binary loader for user programs with segment loading and process creation
 */

/* SPDX-License-Identifier: GPL-3.0-only */

#include <ir0/process.h>
#include <ir0/task_access.h>
#include <asm/elf.h>
#include <ir0/task_ops.h>
#include <ir0/sched.h>
#include <stdint.h>
#include <stddef.h>
#include <string.h>
#include <ir0/kmem.h>
#include <fs/vfs.h>
#include <ir0/ktm/klog.h>
#include <ir0/pmm.h>
#include <ir0/clock.h>
#include <ir0/copy_user.h>
#include <ir0/mm_struct.h>
#include <ir0/oops.h>
#include <ir0/process_domains.h>
#include <ir0/cpu.h>
#include <ir0/signals.h>
#include <ir0/ktm/user_canary.h>
#include <ir0/paging.h>
#include <ir0/mm.h>
#include <ir0/tls.h>
#include <ir0/fpu.h>
#include <ir0/context.h>
#include <ir0/chmod.h>
#include <ir0/capability.h>
#include <ir0/cred.h>
#include <ir0/sysv_shm.h>
#include <config.h>
#include <ir0/ktm/fault.h>
#include <ir0/vdso.h>
#include <ir0/sigtramp.h>
#include <ir0/abi/elf_interp_contract.h>
#include <ir0/errno.h>
#include <ir0/elf64_image.h>
#include <ir0/overflow.h>
#include <ir0/path_user.h>
#include <errno.h>

#define EXEC_SHEBANG_MAX_DEPTH 5 /* Linux exec_binprm() */
#define EXEC_SHEBANG_LINE_MAX  127

/* Compiler optimization hints */
#define likely(x) __builtin_expect(!!(x), 1)
#define unlikely(x) __builtin_expect(!!(x), 0)

/* Use external strstr from string.h */

/* Minimal ELF structures */
typedef struct
{
    unsigned char e_ident[16];
    uint16_t e_type;
    uint16_t e_machine;
    uint32_t e_version;
    uint64_t e_entry;
    uint64_t e_phoff;
    uint64_t e_shoff;
    uint32_t e_flags;
    uint16_t e_ehsize;
    uint16_t e_phentsize;
    uint16_t e_phnum;
    uint16_t e_shentsize;
    uint16_t e_shnum;
    uint16_t e_shstrndx;
} elf64_header_t;

typedef struct
{
    uint32_t p_type;
    uint32_t p_flags;
    uint64_t p_offset;
    uint64_t p_vaddr;
    uint64_t p_paddr;
    uint64_t p_filesz;
    uint64_t p_memsz;
    uint64_t p_align;
} elf64_phdr_t;

/* ELF constants */
#define ELF_MAGIC_0 0x7f
#define ELF_MAGIC_1 'E'
#define ELF_MAGIC_2 'L'
#define ELF_MAGIC_3 'F'
#define ELFCLASS64 2
#define ET_EXEC 2
#define ET_DYN  3
#define PT_LOAD 1
#define PT_DYNAMIC 2
#define PT_INTERP IR0_PT_INTERP

#define DT_NULL     0
#define DT_PLTRELSZ 2
#define DT_SYMTAB   6
#define DT_RELA     7
#define DT_RELASZ   8
#define DT_SYMENT   11
#define DT_JMPREL   23

#define ELF_MAX_RELOCS 1024U

typedef struct
{
    int64_t d_tag;
    uint64_t d_un;
} elf64_dyn_t;

typedef struct
{
    uint64_t r_offset;
    uint64_t r_info;
    int64_t r_addend;
} elf64_rela_t;

typedef struct
{
    uint32_t st_name;
    uint8_t st_info;
    uint8_t st_other;
    uint16_t st_shndx;
    uint64_t st_value;
    uint64_t st_size;
} elf64_sym_t;

/* Maximum program headers processed per executable (bounds cost and table size) */
#define ELF_MAX_PHNUM 64

/* Cap argv/envp enumeration so hostile or buggy user stacks cannot unbounded-scan */

#define AT_NULL   0
#define AT_PHDR   3
#define AT_PHENT  4
#define AT_PHNUM  5
#define AT_BASE   7
#define AT_PAGESZ 6
#define AT_ENTRY  9
#define AT_UID    11
#define AT_EUID   12
#define AT_GID    13
#define AT_EGID   14
#define AT_CLKTCK 17
#define AT_SECURE 23
#define AT_FLAGS  24
#define AT_RANDOM 25
#define AT_EXECFN 31
#define AT_SYSINFO_EHDR 33
#define PT_PHDR   6

#define ELF_AUXV_PAIRS 17
#define ELF_AT_RANDOM_BYTES 16

static int elf_stack_add_size(size_t *total, size_t add)
{
    if (!total || ir0_add_overflow(*total, add, total))
        return -E2BIG;
    return 0;
}

static int elf_image_machine_supported(void *context, uint16_t machine)
{
	(void)context;
	return elf_machine_supported(machine);
}

static int elf_image_type_supported(void *context, uint16_t type)
{
	(void)context;
	return type == IR0_ELF64_ET_EXEC || type == IR0_ELF64_ET_DYN;
}

static int validate_elf_header(const elf64_header_t *header, size_t file_size)
{
	struct ir0_elf64_image image;
	static const struct ir0_elf64_image_ops ops = {
		.machine_supported = elf_image_machine_supported,
		.type_supported = elf_image_type_supported,
	};

	return ir0_elf64_image_inspect(header, file_size, &ops, NULL, &image) == 0;
}

static int exec_buffer_is_elf(const void *data, size_t size)
{
    if (!data || size < 4)
        return 0;
    {
        const uint8_t *b = (const uint8_t *)data;

        return b[0] == 0x7f && b[1] == 'E' && b[2] == 'L' && b[3] == 'F';
    }
}

/*
 * Parse #! interpreter line. Returns 1 on success, 0 if not a shebang,
 * -ENOEXEC on malformed script header.
 */
static int exec_parse_shebang_line(const void *data, size_t size,
                                   char *interp, size_t interp_sz,
                                   char *iarg, size_t iarg_sz)
{
    const char *p = (const char *)data;
    const char *end = p + size;
    const char *line_end;
    const char *path_end;
    size_t path_len;
    size_t arg_len;

    if (!data || size < 2 || p[0] != '#' || p[1] != '!')
        return 0;

    if (interp_sz == 0 || iarg_sz == 0)
        return -ENOEXEC;

    interp[0] = '\0';
    iarg[0] = '\0';

    p += 2;
    while (p < end && (*p == ' ' || *p == '\t'))
        p++;

    line_end = p;
    while (line_end < end && *line_end != '\n' && *line_end != '\r' && *line_end != '\0')
        line_end++;

    if (p >= line_end)
        return -ENOEXEC;

    path_end = line_end;
    while (path_end > p && (path_end[-1] == ' ' || path_end[-1] == '\t'))
        path_end--;

    {
        const char *sp = p;

        while (sp < path_end && *sp != ' ' && *sp != '\t')
            sp++;
        path_len = (size_t)(sp - p);
        if (path_len == 0 || path_len >= interp_sz)
            return -ENOEXEC;
        memcpy(interp, p, path_len);
        interp[path_len] = '\0';

        if (sp < path_end)
        {
            while (sp < path_end && (*sp == ' ' || *sp == '\t'))
                sp++;
            arg_len = (size_t)(path_end - sp);
            if (arg_len >= iarg_sz)
                return -ENOEXEC;
            if (arg_len > 0)
            {
                memcpy(iarg, sp, arg_len);
                iarg[arg_len] = '\0';
            }
        }
    }

    return 1;
}

static char *exec_strdup_kern(const char *s)
{
    size_t n;
    char *d;

    if (!s)
        return NULL;
    n = strlen(s) + 1;
    d = kmalloc(n);
    if (!d)
        return NULL;
    memcpy(d, s, n);
    return d;
}

static void exec_release_string_vector(char *const vec[])
{
	int i;

	if (!vec)
		return;

	for (i = 0; vec[i]; i++)
		kfree((void *)(uintptr_t)vec[i]);
}

static char **exec_build_shebang_argv(const char *interp, const char *iarg,
                                      const char *script_path,
                                      char *const orig_argv[])
{
    int origc = 0;
    int idx = 0;
    int i;
    char **nv;

    if (orig_argv)
    {
        while (orig_argv[origc])
            origc++;
    }

    nv = kcalloc((size_t)origc + 4, sizeof(char *));
    if (!nv)
        return NULL;

    nv[idx++] = exec_strdup_kern(interp);
    if (!nv[0])
        goto fail;
    if (iarg && iarg[0])
    {
        nv[idx++] = exec_strdup_kern(iarg);
        if (!nv[idx - 1])
            goto fail;
    }
    nv[idx++] = exec_strdup_kern(script_path);
    if (!nv[idx - 1])
        goto fail;
    for (i = 1; i < origc; i++)
    {
        nv[idx++] = exec_strdup_kern(orig_argv[i]);
        if (!nv[idx - 1])
            goto fail;
    }
    nv[idx] = NULL;
    return nv;

fail:
    exec_release_string_vector(nv);
    kfree(nv);
    return NULL;
}

/* Load bias of the program image: ET_DYN (PIE) at ELF_ET_DYN_BASE. */
static uint64_t elf_main_bias(const elf64_header_t *header)
{
    return header->e_type == ET_DYN ? IR0_ELF_ET_DYN_BASE : 0;
}

/* First instruction of the program image, AT_ENTRY. */
static uint64_t elf_main_entry(const elf64_header_t *header)
{
    return header->e_entry + elf_main_bias(header);
}

static uint64_t elf_compute_load_base(const elf64_header_t *header, const uint8_t *file_data)
{
    uint16_t phnum = header->e_phnum;
    uint64_t base = (uint64_t)-1;
    elf64_phdr_t *phdr;
    int i;

    if (phnum > ELF_MAX_PHNUM)
        phnum = ELF_MAX_PHNUM;

    if (header->e_phoff > (uint64_t)-1 || !file_data)
        return 0;

    phdr = (elf64_phdr_t *)(file_data + header->e_phoff);

    for (i = 0; i < (int)phnum; i++)
    {
        if (phdr[i].p_type != PT_LOAD)
            continue;
        if (phdr[i].p_vaddr < base)
            base = phdr[i].p_vaddr;
    }

    return (base == (uint64_t)-1) ? 0 : base;
}

/* Page-aligned end of last PT_LOAD — Linux-style initial program break. */
static uint64_t elf_compute_initial_brk(const elf64_header_t *header, const uint8_t *file_data)
{
	uint16_t phnum = header->e_phnum;
	elf64_phdr_t *phdr;
	uint64_t brk = 0;
	int i;

	if (phnum > ELF_MAX_PHNUM)
		phnum = ELF_MAX_PHNUM;
	if (!file_data)
		return 0;
	phdr = (elf64_phdr_t *)(file_data + header->e_phoff);
	for (i = 0; i < (int)phnum; i++)
	{
		uint64_t end;

		if (phdr[i].p_type != PT_LOAD)
			continue;
		end = phdr[i].p_vaddr + phdr[i].p_memsz;
		end = (end + 0xFFFULL) & ~0xFFFULL;
		if (end > brk)
			brk = end;
	}
	/*
	 * Initial break is the first page after the last PT_LOAD (Linux).
	 * Do not jump to USER_HEAP_BASE: that leaves a multi‑hundred‑MiB hole
	 * between &_end and the break which a libc may touch as heap
	 * without a brk/mmap (present=1 SEGV on supervisor identity, e.g.
	 * addr=0x1020000). Growth through the identity window
	 * is handled by map_page split_huge + COW (see page_fault).
	 */
	return brk;
}

static uint64_t elf_compute_at_phdr(const elf64_header_t *header, const uint8_t *file_data)
{
    uint16_t phnum = header->e_phnum;
    elf64_phdr_t *phdr;
    int i;

    if (phnum > ELF_MAX_PHNUM)
        phnum = ELF_MAX_PHNUM;

    if (header->e_phoff > (uint64_t)-1 || !file_data)
        return 0;

    phdr = (elf64_phdr_t *)(file_data + header->e_phoff);

    for (i = 0; i < (int)phnum; i++)
    {
        if (phdr[i].p_type == PT_PHDR)
            return phdr[i].p_vaddr;
    }

    for (i = 0; i < (int)phnum; i++)
    {
        if (phdr[i].p_type != PT_LOAD)
            continue;
        if (header->e_phoff >= phdr[i].p_offset &&
            header->e_phoff < phdr[i].p_offset + phdr[i].p_filesz)
            return phdr[i].p_vaddr + (header->e_phoff - phdr[i].p_offset);
    }

    return 0;
}

static void elf_fill_random_bytes(uint8_t *buf, size_t len)
{
    uint64_t tsc;
    size_t i;

    tsc = timer_read();
    if (tsc == 0)
        tsc = 0x5851f42d4c957f2dULL;

    for (i = 0; i < len; i++)
    {
        tsc = tsc * 6364136223846793005ULL + 1ULL;
        buf[i] = (uint8_t)(tsc >> 33);
    }
}

static int elf_file_off_for_vaddr(const elf64_phdr_t *phdr, uint16_t phnum,
                                  uint64_t vaddr, size_t file_size,
                                  uint64_t *off, uint64_t *avail)
{
    uint16_t i;

    if (!phdr || !off || !avail)
        return -1;

    for (i = 0; i < phnum; i++)
    {
        uint64_t start;
        uint64_t end;

        if (phdr[i].p_type != PT_LOAD || phdr[i].p_filesz == 0)
            continue;
        start = phdr[i].p_vaddr;
        end = start + phdr[i].p_filesz;
        if (vaddr < start || vaddr >= end)
            continue;
        *off = phdr[i].p_offset + (vaddr - start);
        *avail = end - vaddr;
        if (*off >= (uint64_t)file_size)
            return -1;
        if (*avail > (uint64_t)file_size - *off)
            *avail = (uint64_t)file_size - *off;
        return 0;
    }
    return -1;
}

/*
 * An ET_EXEC with no PT_INTERP may still carry DT_RELA (GLOB_DAT). Apply
 * those local relocations here. A named PT_INTERP that is not on the
 * filesystem is -ENOENT and never reaches this path.
 */
static int elf_apply_local_relocs(elf64_header_t *header, uint8_t *file_data,
                                  size_t file_size, address_space_root_t root)
{
    uint16_t phnum;
    elf64_phdr_t *phdr;
    uint64_t rela_va = 0;
    uint64_t rela_sz = 0;
    uint64_t jmprel_va = 0;
    uint64_t pltrel_sz = 0;
    uint64_t symtab_va = 0;
    uint64_t syment = sizeof(elf64_sym_t);
    uint64_t dyn_off = 0;
    uint64_t dyn_avail = 0;
    size_t di;
    unsigned applied = 0;

    if (!header || !file_data || !root)
        return 0;
    if (header->e_type != ET_EXEC)
        return 0;

    phnum = header->e_phnum;
    if (phnum > ELF_MAX_PHNUM)
        phnum = ELF_MAX_PHNUM;
    phdr = (elf64_phdr_t *)(file_data + header->e_phoff);

    for (di = 0; di < phnum; di++)
    {
        if (phdr[di].p_type != PT_DYNAMIC)
            continue;
        if (phdr[di].p_offset >= file_size ||
            phdr[di].p_filesz > (uint64_t)file_size - phdr[di].p_offset)
            return -1;
        dyn_off = phdr[di].p_offset;
        dyn_avail = phdr[di].p_filesz;
        break;
    }
    if (dyn_avail < sizeof(elf64_dyn_t))
        return 0;

    for (di = 0; (di + 1) * sizeof(elf64_dyn_t) <= dyn_avail; di++)
    {
        elf64_dyn_t *d = (elf64_dyn_t *)(file_data + dyn_off + di * sizeof(elf64_dyn_t));

        if (d->d_tag == DT_NULL)
            break;
        if (d->d_tag == DT_RELA)
            rela_va = d->d_un;
        else if (d->d_tag == DT_RELASZ)
            rela_sz = d->d_un;
        else if (d->d_tag == DT_JMPREL)
            jmprel_va = d->d_un;
        else if (d->d_tag == DT_PLTRELSZ)
            pltrel_sz = d->d_un;
        else if (d->d_tag == DT_SYMTAB)
            symtab_va = d->d_un;
        else if (d->d_tag == DT_SYMENT && d->d_un != 0)
            syment = d->d_un;
    }

    if (syment < sizeof(elf64_sym_t))
        return -1;

    {
        uint64_t tables[2][2] = {
            { rela_va, rela_sz },
            { jmprel_va, pltrel_sz },
        };
        size_t t;

        for (t = 0; t < 2; t++)
        {
            uint64_t va = tables[t][0];
            uint64_t sz = tables[t][1];
            uint64_t off = 0;
            uint64_t avail = 0;
            uint64_t n;
            uint64_t i;

            if (va == 0 || sz < sizeof(elf64_rela_t))
                continue;
            if (elf_file_off_for_vaddr(phdr, phnum, va, file_size, &off, &avail) != 0)
                return -1;
            if (sz > avail)
                sz = avail;
            n = sz / sizeof(elf64_rela_t);
            if (n > ELF_MAX_RELOCS)
                n = ELF_MAX_RELOCS;
            for (i = 0; i < n; i++)
            {
                elf64_rela_t *r = (elf64_rela_t *)(file_data + off + i * sizeof(elf64_rela_t));
                uint32_t type = (uint32_t)(r->r_info & 0xffffffffULL);
                uint32_t symi = (uint32_t)(r->r_info >> 32);
                uint64_t sym_value = 0;
                uint64_t value = 0;

                if (!elf_reloc_is_relative(type))
                {
                    uint64_t sym_va;
                    uint64_t sym_off = 0;
                    uint64_t sym_avail = 0;
                    elf64_sym_t *sym;

                    if (symtab_va == 0)
                        continue;
                    sym_va = symtab_va + (uint64_t)symi * syment;
                    if (elf_file_off_for_vaddr(phdr, phnum, sym_va, file_size,
                                               &sym_off, &sym_avail) != 0)
                        return -1;
                    if (sym_avail < sizeof(elf64_sym_t))
                        return -1;
                    sym = (elf64_sym_t *)(file_data + sym_off);
                    sym_value = sym->st_value;
                }
                if (elf_local_reloc_value(type, 0, sym_value, r->r_addend,
                                          &value) != 0)
                    continue;
                if (copy_to_user_mm(root, (uintptr_t)r->r_offset, &value,
                                    sizeof(value)) != 0)
                    return -1;
                applied++;
            }
        }
    }

    if (applied > 0)
        klog_debug_fmt("ELF", "applied %x local relocs", applied);
    return 0;
}

/* Load ELF segments into memory at correct virtual addresses */
#define ELF_LOAD_PLAN_MAX ELF_MAX_PHNUM

/*
 * Set-user-ID / set-group-ID on exec. Taken from the open file the image is
 * read from, committed once the old image is gone: from there every failure
 * ends the task, so a failed exec returns with no raised credentials.
 */
struct exec_setid
{
	int raise_uid;
	int raise_gid;
	uint32_t new_euid;
	uint32_t new_egid;
};

/* One file execve(2) read whole. */
struct exec_file
{
	char *path; /* the file itself, no symlink */
	uint8_t *data;
	size_t size;
};

/* What is about to run, complete before the old image is touched. */
struct exec_program
{
	struct exec_file main;
	struct exec_file interp; /* its PT_INTERP; no data without one */
	struct exec_setid setid;
	char **argv; /* a script's; NULL: the caller's */
	uint64_t at_phdr;
	uint64_t at_base;
	uint64_t entry;
};

struct elf_load_segment
{
	uintptr_t start;
	uintptr_t end;
	uint32_t flags;
};

struct elf_load_plan
{
	address_space_root_t root;
	unsigned count;
	struct elf_load_segment segments[ELF_LOAD_PLAN_MAX];
};

struct elf_process_load_context
{
	mm_struct_t *mm;
	address_space_root_t address_space_root;
	uint64_t load_bias;
	struct elf_load_plan *plan;
};

static int elf_load_plan_add(struct elf_load_plan *plan, uintptr_t start,
			     size_t length, uint32_t flags)
{
	if (!plan || length == 0 || plan->count >= ELF_LOAD_PLAN_MAX ||
	    start > UINTPTR_MAX - length)
		return -1;
	plan->segments[plan->count].start = start;
	plan->segments[plan->count].end = start + length;
	plan->segments[plan->count].flags = flags;
	plan->count++;
	return 0;
}

static int elf_load_plan_seal(const struct elf_load_plan *plan)
{
	unsigned i;

	if (!plan || !plan->root)
		return -1;
	for (i = 0; i < plan->count; i++)
	{
		uintptr_t page;

		for (page = plan->segments[i].start;
		     page < plan->segments[i].end; page += PAGE_SIZE_4KB)
		{
			uint64_t final_flags = PAGE_USER;
			unsigned j;

			for (j = 0; j < plan->count; j++)
			{
				if (page < plan->segments[j].start ||
				    page >= plan->segments[j].end)
					continue;
				if (plan->segments[j].flags & IR0_ELF64_PF_W)
					final_flags |= PAGE_RW;
				if (plan->segments[j].flags & IR0_ELF64_PF_X)
					final_flags |= PAGE_EXEC;
			}
			if (protect_user_region_in_directory(plan->root, page,
							     PAGE_SIZE_4KB,
							     final_flags) != 0)
				return -1;
			if (page > UINTPTR_MAX - PAGE_SIZE_4KB)
				return -1;
		}
	}
	return 0;
}

static int elf_process_map_segment(void *opaque, uint64_t vaddr, uint64_t memsz,
				   uint32_t segment_flags)
{
	struct elf_process_load_context *context = opaque;
	uintptr_t biased = vaddr + context->load_bias;
	uintptr_t aligned;
	size_t size;
	uint64_t page_flags = PAGE_USER | PAGE_RW;
	int ret;

	if (biased < vaddr || biased + memsz < biased || biased + memsz + 0xFFF < biased)
		return -1;
	if (memsz == 0)
		return 0;
	aligned = biased & ~0xFFFULL;
	size = (size_t)(((biased + memsz + 0xFFFULL) & ~0xFFFULL) - aligned);
	if (elf_load_plan_add(context->plan, aligned, size, segment_flags) != 0)
		return -1;
	mmap_write_lock(context->mm);
	ret = map_user_region_in_directory(context->address_space_root, aligned,
					   size, page_flags);
	mmap_write_unlock(context->mm);
	return ret;
}

static int elf_process_copy_segment(void *opaque, uint64_t vaddr,
				    const void *source, uint64_t length)
{
	struct elf_process_load_context *context = opaque;
	uint64_t biased = vaddr + context->load_bias;

	if (biased < vaddr || length > (uint64_t)(size_t)-1)
		return -1;
	return copy_to_user_mm(context->address_space_root, biased, source,
			       (size_t)length);
}

static int elf_process_zero_segment(void *opaque, uint64_t vaddr, uint64_t length)
{
	struct elf_process_load_context *context = opaque;
	uint64_t biased = vaddr + context->load_bias;

	if (biased < vaddr || length > (uint64_t)(size_t)-1)
		return -1;
	return clear_user_mm(context->address_space_root, biased, (size_t)length);
}

/*
 * Remember the PT_LOADs just mapped (Linux: the exec VMAs a core dump walks
 * and names in NT_FILE). @interp says they come from the interpreter.
 */
static void elf_image_record(process_t *process, const elf64_header_t *header,
			     const uint8_t *file_data, uint64_t load_bias,
			     uint32_t interp)
{
	struct mm_exec_image *img;
	const elf64_phdr_t *phdr;
	uint16_t phnum = header->e_phnum;
	uint16_t i;

	if (!process->mm)
		return;
	img = &process->mm->image;
	if (phnum > ELF_MAX_PHNUM)
		phnum = ELF_MAX_PHNUM;
	phdr = (const elf64_phdr_t *)(file_data + header->e_phoff);
	for (i = 0; i < phnum && img->nr_segs < MM_IMAGE_SEGS; i++)
	{
		struct mm_image_seg *seg = &img->segs[img->nr_segs];
		uint64_t va = phdr[i].p_vaddr + load_bias;

		if (phdr[i].p_type != PT_LOAD || phdr[i].p_memsz == 0)
			continue;
		seg->start = va & ~0xFFFULL;
		seg->end = (va + phdr[i].p_memsz + 0xFFFULL) & ~0xFFFULL;
		seg->pgoff = phdr[i].p_offset / PAGE_SIZE_4KB;
		seg->flags = phdr[i].p_flags;
		seg->interp = interp;
		img->nr_segs++;
	}
}

static int elf_load_segments(elf64_header_t *header, uint8_t *file_data, size_t file_size,
			     process_t *process, uint64_t load_bias, int apply_local_relocs,
			     struct elf_load_plan *plan, uint32_t interp)
{
	struct elf_process_load_context context = {
		.mm = process->mm,
		.address_space_root = process_pgd(process),
		.load_bias = load_bias,
		.plan = plan,
	};
	struct ir0_elf64_image image;
	static const struct ir0_elf64_image_ops ops = {
		.machine_supported = elf_image_machine_supported,
		.type_supported = elf_image_type_supported,
		.map_segment = elf_process_map_segment,
		.copy_segment = elf_process_copy_segment,
		.zero_segment = elf_process_zero_segment,
	};

	if (!context.address_space_root || !plan ||
	    ir0_elf64_image_load(file_data, file_size, &ops, &context, &image) != 0)
	{
		klog_debug("ELF", "common image load failed");
		return -1;
	}

	if (apply_local_relocs &&
	    elf_apply_local_relocs(header, file_data, file_size,
				  context.address_space_root) != 0)
	{
		klog_debug("ELF", "local reloc apply failed");
		return -1;
	}

	elf_image_record(process, header, file_data, load_bias, interp);
	return 0;
}

static int elf_map_interp(process_t *process, struct exec_program *prog,
			  struct elf_load_plan *plan)
{
	elf64_header_t *header = (elf64_header_t *)prog->interp.data;
	uint64_t min_vaddr = elf_compute_load_base(header, prog->interp.data);
	uint64_t load_bias = 0;

	if (header->e_type == ET_DYN)
	{
		/* Linux load_elf_interp(): where mmap(NULL) would put it. */
		uint64_t first = min_vaddr & ~0xFFFULL;
		uint64_t end = elf_compute_initial_brk(header,
						       prog->interp.data);
		uintptr_t va = 0;

		if (end > first)
			va = mm_pick_free_va_topdown(process,
						     process_pgd(process),
						     (size_t)(end - first));
		if (!va)
			return -ENOMEM;
		load_bias = (uint64_t)va - first;
	}
	memset(plan, 0, sizeof(*plan));
	plan->root = process_pgd(process);
	if (elf_load_segments(header, prog->interp.data, prog->interp.size,
			      process, load_bias, 0, plan, 1) != 0)
		return -ENOEXEC;
	(void)ir0_elf64_interp_at_base(min_vaddr, load_bias, &prog->at_base);
	(void)ir0_elf64_interp_entry(header->e_type, header->e_entry, load_bias,
				     &prog->entry);
	return 0;
}

/*
 * Map the program and its interpreter into @process, then set the final page
 * permissions. prog->entry becomes the first user instruction; AT_ENTRY is
 * elf_main_entry() all the same.
 */
static int elf_map_program(process_t *process, struct exec_program *prog)
{
	elf64_header_t *header = (elf64_header_t *)prog->main.data;
	int has_interp = prog->interp.data != NULL;
	struct elf_load_plan interp_plan;
	struct elf_load_plan main_plan;
	struct mm_exec_image *image = &process->mm->image;

	memset(image, 0, sizeof(*image));
	memset(&main_plan, 0, sizeof(main_plan));
	main_plan.root = process_pgd(process);
	if (elf_load_segments(header, prog->main.data, prog->main.size, process,
			      elf_main_bias(header), !has_interp, &main_plan,
			      0) != 0)
		return -ENOEXEC;
	if (has_interp)
	{
		strncpy(image->interp_path, prog->interp.path,
			sizeof(image->interp_path) - 1);
		if (elf_map_interp(process, prog, &interp_plan) != 0 ||
		    elf_load_plan_seal(&interp_plan) != 0)
			return -ENOEXEC;
	}
	if (elf_load_plan_seal(&main_plan) != 0)
		return -ENOEXEC;
	if (has_interp)
		klog_debug("ELF", "PT_INTERP_OK");
	return 0;
}

/* Dummy entry: spawn() needs a function pointer; ELF overwrites the IP. */
static void elf_dummy_entry(void)
{
    /* This should never be called as we override the task IP */
    panic("ELF dummy entry should never be called :)");
}

/* Create a new process for the ELF program */
static process_t *elf_create_process(elf64_header_t *header, const char *path)
{
    klog_debug_fmt("ELF", "Creating process for %s with entry point 0x%x", path, (unsigned)((uint32_t)header->e_entry));

    /* Extract basename for process name */
    const char *basename = path;
    const char *last_slash = path;
    while (*path) {
        if (*path == '/') last_slash = path + 1;
        path++;
    }
    basename = last_slash;

    /*
     * A user task with its own page directory, not started yet: another CPU
     * would run it before its segments and stack exist. The entry point is
     * the image's, set by the caller.
     */
    process_t *process = create_task(elf_dummy_entry, basename, USER_MODE);
    if (!process)
    {
        klog_debug("ELF", "Failed to create process");
        return NULL;
    }
    /* Set up user mode execution */
    /* spawn() already set up the process structure correctly */
    /* We just need to set the entry point (will be done after loading segments) */
    
    /* Set entry point (will be adjusted after segments are loaded) */
    task_set_ip(&process->task, elf_main_entry(header));
    task_set_user_segments(&process->task);

    /* Stack window is USER_STACK_TOP (spawn_user / process_set_stack_layout). */

    /* Enable interrupts in user mode */
    task_set_flags(&process->task, task_initial_user_status());

    klog_debug_fmt("ELF", "Process created with PID %x", (unsigned)(process->task.pid));
    klog_debug_fmt("ELF", "Entry point: 0x%x", (unsigned)((uint32_t)task_get_ip(&process->task)));
    klog_debug_fmt("ELF", "Stack: 0x%x", (unsigned)((uint32_t)task_get_sp(&process->task)));

    return process;
}

/* Linux begin_new_exec(): the last component of the name execve(2) ran. */
static void exec_set_comm(process_t *proc, const char *filename)
{
	const char *name = strrchr(filename, '/');

	name = name ? name + 1 : filename;
	strncpy(proc->comm, name, sizeof(proc->comm) - 1);
	proc->comm[sizeof(proc->comm) - 1] = '\0';
}

/**
 * elf_setup_stack - argc/argv/envp + auxv (SysV ABI stack; ISA-neutral).
 * @process: Process to set up stack for
 * @argv: Command line arguments (NULL-terminated)
 * @envp: Environment variables (NULL-terminated)
 * @filename: The name execve(2) ran, AT_EXECFN
 *
 * Stack: argc, argv[], envp[], auxv, strings.
 * Entry registers (task_set_arg0/1/2): argc, argv, envp.
 */
static int elf_setup_stack(process_t *process, char *const argv[], char *const envp[],
                           const elf64_header_t *header, uint64_t at_phdr,
                           uint64_t at_base, const char *filename)
{
    int vdso_ok;

    if (!process || process->mode != USER_MODE)
        return -1;

    vdso_ok = (vdso_map(process) == 0);
    if (!vdso_ok)
    {
        klog_debug("ELF", "vDSO map failed (continuing without AT_SYSINFO_EHDR)");
    }
    /* -ENOSYS: the ISA requires SA_RESTORER (x86-64), nothing to map. */
    if (sigtramp_map(process) < 0 && sigtramp_addr() != 0)
        klog_debug("ELF", "sigreturn trampoline map failed");

    /* Count arguments; sys_exec() bounded them by the argument space. */
    int argc = 0;
    if (argv)
    {
        while (argv[argc])
            argc++;
    }
    /*
     * Linux 5.18 do_execveat_common(): an empty argv reaches the image as
     * { "" }, so argv[0] is never NULL.
     */
    if (argc == 0)
    {
        static char *const empty_argv[] = { "", NULL };

        argv = empty_argv;
        argc = 1;
    }

    /* Count environment variables */
    int envc = 0;
    if (envp)
    {
        while (envp[envc])
            envc++;
    }
    
    /* Calculate total stack size needed */
    size_t strings_size = 0;
    size_t stack_size;
    size_t stack_available;
    
    /* Calculate argv strings size */
    for (int i = 0; i < argc; i++)
    {
        if (argv[i])
        {
            size_t len = strlen(argv[i]);

            if (len == SIZE_MAX ||
                elf_stack_add_size(&strings_size, len + 1) != 0)
                return -E2BIG;
        }
    }
    
    /* Calculate envp strings size */
    for (int i = 0; i < envc; i++)
    {
        if (envp[i])
        {
            size_t len = strlen(envp[i]);

            if (len == SIZE_MAX ||
                elf_stack_add_size(&strings_size, len + 1) != 0)
                return -E2BIG;
        }
    }
    
    if (elf_stack_add_size(&strings_size, strlen(filename) + 1) != 0)
        return -E2BIG;

    /* Total size: argc slot + argv[] + envp[] + auxv[] + strings + alignment */
    stack_size = sizeof(uint64_t);
    if (elf_stack_add_size(&stack_size,
                           (size_t)(argc + 1) * sizeof(uint64_t)) != 0 ||
        elf_stack_add_size(&stack_size,
                           (size_t)(envc + 1) * sizeof(uint64_t)) != 0 ||
        elf_stack_add_size(&stack_size,
                           (size_t)ELF_AUXV_PAIRS * 2 * sizeof(uint64_t)) != 0 ||
        elf_stack_add_size(&stack_size, ELF_AT_RANDOM_BYTES) != 0 ||
        elf_stack_add_size(&stack_size, strings_size) != 0 ||
        elf_stack_add_size(&stack_size, 16) != 0)
        return -E2BIG;
    
    /* Leave 256 bytes margin for safety */
    size_t stack_margin = 256;
    if (process_stack_size(process) <= stack_margin)
        return -ENOMEM;
    stack_available = process_stack_size(process) - stack_margin;
    if (stack_size > stack_available)
    {
        klog_debug_fmt("ELF", "ERROR - Stack too small for arguments (need %x bytes, have %x)", (unsigned)((uint32_t)stack_size), (unsigned)((uint32_t)process_stack_size(process)));
        return -ENOMEM;
    }
    
    /* Switch to process page directory temporarily (after kernel heap allocs) */
    uint64_t *argv_ptrs = (uint64_t *)kcalloc((size_t)argc + 1, sizeof(uint64_t));
    uint64_t *envp_ptrs = (uint64_t *)kcalloc((size_t)envc + 1, sizeof(uint64_t));

    if (!argv_ptrs || !envp_ptrs)
    {
        if (argv_ptrs)
            kfree(argv_ptrs);
        if (envp_ptrs)
            kfree(envp_ptrs);
        return -1;
    }

    /*
     * A NULL entry inside argv/envp leaves its slot untouched by the copy
     * loops below, and kmalloc does not zero: without this the user-visible
     * argv[] would carry a stale kernel-heap qword as a string pointer.
     */
    memset(argv_ptrs, 0, (size_t)(argc + 1) * sizeof(uint64_t));
    memset(envp_ptrs, 0, (size_t)(envc + 1) * sizeof(uint64_t));

    uint64_t stack_top = process_stack_start(process) + process_stack_size(process);
    uint64_t stack_base = stack_top - stack_size;
    uint64_t argc_slot;
    uint64_t argv_array;
    uint64_t envp_array;
    uint64_t auxv_base;
    uint64_t random_base;
    uint64_t strings_base;
    uint64_t current_string_ptr;
    address_space_root_t root = process_pgd(process);

    stack_base &= ~0xFULL;

    argc_slot = stack_base;
    argv_array = argc_slot + sizeof(uint64_t);
    envp_array = argv_array + (argc + 1) * sizeof(uint64_t);
    auxv_base = envp_array + (envc + 1) * sizeof(uint64_t);
    random_base = auxv_base + ELF_AUXV_PAIRS * 2 * sizeof(uint64_t);
    strings_base = random_base + ELF_AT_RANDOM_BYTES;

    /* Copy argv/env strings into userspace */
    current_string_ptr = strings_base;

    for (int i = 0; i < argc; i++)
    {
        if (argv[i])
        {
            size_t len = strlen(argv[i]) + 1;

            if (copy_to_user_mm(root, current_string_ptr,
                                                 argv[i], len) != 0)
            {
                kfree(argv_ptrs);
                kfree(envp_ptrs);
                return -1;
            }
            argv_ptrs[i] = current_string_ptr;
            current_string_ptr += len;
        }
    }

    for (int i = 0; i < envc; i++)
    {
        if (envp[i])
        {
            size_t len = strlen(envp[i]) + 1;

            if (copy_to_user_mm(root, current_string_ptr,
                                                 envp[i], len) != 0)
            {
                kfree(argv_ptrs);
                kfree(envp_ptrs);
                return -1;
            }
            envp_ptrs[i] = current_string_ptr;
            current_string_ptr += len;
        }
    }

    if (copy_to_user_mm(root, current_string_ptr, filename,
                        strlen(filename) + 1) != 0)
    {
        kfree(argv_ptrs);
        kfree(envp_ptrs);
        return -1;
    }

    /* argc at [RSP+0] per SysV ABI process entry stack contract. */
    {
        uint64_t argc_q = (uint64_t)argc;
        if (copy_to_user_mm(root, argc_slot, &argc_q, sizeof(uint64_t)) != 0)
        {
            kfree(argv_ptrs);
            kfree(envp_ptrs);
            return -1;
        }
    }

    /* argv[] */
    for (int i = 0; i < argc; i++)
    {
        uint64_t ptr = argv_ptrs[i];

        if (copy_to_user_mm(root,
                argv_array + (size_t)i * sizeof(uint64_t),
                &ptr, sizeof(uint64_t)) != 0)
        {
            kfree(argv_ptrs);
            kfree(envp_ptrs);
            return -1;
        }
    }

    {
        uint64_t zero = 0;

        if (copy_to_user_mm(root,
                argv_array + (size_t)argc * sizeof(uint64_t),
                &zero, sizeof(uint64_t)) != 0)
        {
            kfree(argv_ptrs);
            kfree(envp_ptrs);
            return -1;
        }
    }

    /* envp[] */
    for (int i = 0; i < envc; i++)
    {
        uint64_t ptr = envp_ptrs[i];

        if (copy_to_user_mm(root,
                envp_array + (size_t)i * sizeof(uint64_t),
                &ptr, sizeof(uint64_t)) != 0)
        {
            kfree(argv_ptrs);
            kfree(envp_ptrs);
            return -1;
        }
    }

    {
        uint64_t zero = 0;

        if (copy_to_user_mm(root,
                envp_array + (size_t)envc * sizeof(uint64_t),
                &zero, sizeof(uint64_t)) != 0)
        {
            kfree(argv_ptrs);
            kfree(envp_ptrs);
            return -1;
        }
    }

    /* 16-byte AT_RANDOM seed on stack */
    {
        uint8_t random_seed[ELF_AT_RANDOM_BYTES];

        elf_fill_random_bytes(random_seed, sizeof(random_seed));
        if (copy_to_user_mm(root, random_base, random_seed,
                                             sizeof(random_seed)) != 0)
        {
            kfree(argv_ptrs);
            kfree(envp_ptrs);
            return -1;
        }
    }

    /* auxv[] follows the envp NULL (Linux create_elf_tables()) */
    {
        uint64_t at_secure = process ? process->at_secure : 0;
        uint64_t at_vdso = vdso_ok ? vdso_ehdr() : 0;

        struct
        {
            uint64_t a_type;
            uint64_t a_val;
        } auxv[ELF_AUXV_PAIRS] = {
            { AT_PHDR, at_phdr },
            { AT_PHENT, header ? header->e_phentsize : 0 },
            { AT_PHNUM, header ? header->e_phnum : 0 },
            { AT_UID, process->uid },
            { AT_EUID, process->euid },
            { AT_GID, process->gid },
            { AT_EGID, process->egid },
            { AT_CLKTCK, USER_HZ },
            { AT_SECURE, at_secure },
            { AT_FLAGS, 0 },
            { AT_RANDOM, random_base },
            { AT_PAGESZ, 4096 },
            { AT_BASE, at_base },
            { AT_ENTRY, task_get_ip(&process->task) },
            { AT_SYSINFO_EHDR, at_vdso },
            { AT_EXECFN, current_string_ptr },
            { AT_NULL, 0 },
        };
        size_t i;

        /* Linux mm->saved_auxv: what NT_AUXV of a core dump reports. */
        _Static_assert(ELF_AUXV_PAIRS <= MM_SAVED_AUXV_PAIRS,
                       "saved_auxv holds the whole auxv");
        if (process->mm)
            memcpy(process->mm->image.saved_auxv, auxv, sizeof(auxv));
        for (i = 0; i < ELF_AUXV_PAIRS; i++)
        {
            uint64_t off = i * 2 * sizeof(uint64_t);

            if (copy_to_user_mm(root, auxv_base + off,
                    &auxv[i].a_type, sizeof(uint64_t)) != 0 ||
                copy_to_user_mm(root,
                    auxv_base + off + sizeof(uint64_t),
                    &auxv[i].a_val, sizeof(uint64_t)) != 0)
            {
                kfree(argv_ptrs);
                kfree(envp_ptrs);
                return -1;
            }
        }
    }

    /*
     * The image is laid out below stack_top with 16 bytes of slack left over
     * (the +16 in stack_size, plus whatever the 16-byte align-down of
     * stack_base adds). Stamp it so an overwrite is caught where it happens
     * instead of surfacing later as a bad length or a stale pointer.
     */
    ktm_user_canary_install(root, stack_top, (uint32_t)process->task.pid);

    task_set_sp(&process->task, argc_slot);
    task_set_frame_pointer(&process->task, argc_slot);

    /* SysV entry: arg0=argc, arg1=argv, arg2=envp (x86 rdi/rsi/rdx, ARM x0/x1/x2). */
    task_set_arg0(&process->task, (uint64_t)argc);
    task_set_arg1(&process->task, argv_array);
    task_set_arg2(&process->task, envp_array);
    process->exec_envp_user = envp_array;

    kfree(argv_ptrs);
    kfree(envp_ptrs);
    
    klog_debug_fmt("ELF", "Stack initialized: argc=%x, argv=%x, envp=%x", (unsigned)(argc), (unsigned)((uint32_t)argv_array), (unsigned)((uint32_t)envp_array));

    {
        int env_rc = process_saved_environ_set(process, envp);

        if (env_rc < 0)
            return env_rc;
    }

    {
        int cmd_rc = process_saved_cmdline_set(process, argv);

        if (cmd_rc < 0)
            return cmd_rc;
    }

    return 0;
}

static void exec_setid_collect(struct vfs_file *f, struct exec_setid *out)
{
	const process_t *proc = process_get_current();
	stat_t st;

	memset(out, 0, sizeof(*out));
	if (vfs_fstat(f, &st) != 0 || !(st.st_mode & (S_ISUID | S_ISGID)))
		return;
	if (proc->no_new_privs || !vfs_path_allows_setid(f->path))
	{
		klog_notice_fmt("EXEC", "%s: ignoring set-id bits on %s",
				proc->no_new_privs ? "no_new_privs"
						   : "nosuid mount", f->path);
		return;
	}
	if (st.st_mode & S_ISUID)
	{
		out->raise_uid = 1;
		out->new_euid = (uint32_t)st.st_uid;
	}
	if (st.st_mode & S_ISGID)
	{
		out->raise_gid = 1;
		out->new_egid = (uint32_t)st.st_gid;
	}
}

static void exec_setid_commit(process_t *proc, const struct exec_setid *setid)
{
	uint32_t old_euid;
	uint32_t old_egid;

	old_euid = proc->euid;
	old_egid = proc->egid;

	if (setid->raise_uid)
		proc->euid = setid->new_euid;
	if (setid->raise_gid)
		proc->egid = setid->new_egid;

	/* POSIX: the saved IDs track the effective IDs of the new image. */
	proc->suid = proc->euid;
	proc->sgid = proc->egid;
	cap_bprm_creds_from_file(proc, old_euid, old_egid);
	proc->at_secure = (proc->uid != proc->euid || proc->gid != proc->egid);

	if (setid->raise_uid || setid->raise_gid)
		klog_notice_fmt("EXEC",
				"set-id exec: pid=%u uid=%u euid=%u gid=%u egid=%u",
				(unsigned)proc->task.pid, (unsigned)proc->uid,
				(unsigned)proc->euid, (unsigned)proc->gid,
				(unsigned)proc->egid);
}

static void exec_file_release(struct exec_file *file)
{
	kfree(file->path);
	kfree(file->data);
	memset(file, 0, sizeof(*file));
}

/* Open @path once and take all exec needs of it: name, bytes and IDs. */
static int exec_file_read(const char *path, struct exec_file *file,
			  struct exec_setid *setid)
{
	struct vfs_file *f;
	void *data = NULL;
	int ret = vfs_open_exec(path, &f);

	if (ret != 0)
		return ret;
	ret = vfs_read_all(f, &data, &file->size);
	if (ret == 0)
	{
		file->data = data;
		file->path = exec_strdup_kern(f->path);
		if (!file->path)
			ret = -ENOMEM;
		if (setid)
			exec_setid_collect(f, setid);
	}
	vfs_close(f);
	if (ret != 0)
		exec_file_release(file);
	return ret;
}

/* The same of a file the program names: from the caller's root and cwd. */
static int exec_file_read_named(const char *name, struct exec_file *file,
				struct exec_setid *setid)
{
	char *path __free(kfree) = kmalloc(IR0_VFS_PATH_MAX);
	int ret;

	if (!path)
		return -ENOMEM;
	ret = ir0_resolve_kpath_at(NULL, name, path, IR0_VFS_PATH_MAX);
	return ret != 0 ? ret : exec_file_read(path, file, setid);
}

static void exec_program_release(struct exec_program *prog)
{
	exec_file_release(&prog->main);
	exec_file_release(&prog->interp);
	exec_release_string_vector(prog->argv);
	kfree(prog->argv);
	prog->argv = NULL;
}

/*
 * prog->main holds a script: read its interpreter in its place and put the
 * interpreter, its argument and @name in front of the arguments. *@name is a
 * heap string, replaced by the interpreter's.
 */
static int exec_script_step(struct exec_program *prog, char **name,
			    char *const argv[])
{
	char interp[EXEC_SHEBANG_LINE_MAX + 1];
	char iarg[EXEC_SHEBANG_LINE_MAX + 1];
	char **next;
	char *next_name;
	int ret = exec_parse_shebang_line(prog->main.data, prog->main.size,
					  interp, sizeof(interp), iarg,
					  sizeof(iarg));

	if (ret <= 0)
		return ret < 0 ? ret : -ENOEXEC;
	next = exec_build_shebang_argv(interp, iarg[0] ? iarg : NULL, *name,
				       prog->argv ? prog->argv : argv);
	next_name = exec_strdup_kern(interp);
	exec_release_string_vector(prog->argv);
	kfree(prog->argv);
	prog->argv = next;
	if (!next || !next_name)
	{
		kfree(next_name);
		return -ENOMEM;
	}
	kfree(*name);
	*name = next_name;
	exec_file_release(&prog->main);
	return exec_file_read_named(interp, &prog->main, &prog->setid);
}

static int exec_load_interp(struct exec_program *prog)
{
	char path[IR0_ELF_INTERP_PATH_MAX + 1];
	int ret = ir0_elf64_read_interp_path(prog->main.data, prog->main.size,
					     path, sizeof(path));

	if (ret != 0)
		return ret > 0 ? 0 : -ENOEXEC;
	ret = exec_file_read_named(path, &prog->interp, NULL);
	if (ret == 0 &&
	    !validate_elf_header((elf64_header_t *)prog->interp.data,
				 prog->interp.size))
		ret = -ELIBBAD;
	return ret;
}

/*
 * Read the program at @path, which the caller named @filename: scripts are
 * followed to their interpreter. Every error an execve(2) returns over its
 * files is found here. exec_program_release() frees @prog either way.
 */
static int exec_program_load(struct exec_program *prog, const char *path,
			     const char *filename, char *const argv[])
{
	elf64_header_t *header;
	char *name;
	int depth;
	int ret;

	memset(prog, 0, sizeof(*prog));
	/*
	 * The image is the largest single kernel allocation there is, so the
	 * first one to fail when the heap fragments.
	 */
	if (KTM_FAULT_HIT("exec.read_file"))
		return -ENOMEM;
	name = exec_strdup_kern(filename);
	if (!name)
		return -ENOMEM;
	ret = exec_file_read(path, &prog->main, &prog->setid);
	for (depth = 0; ret == 0 && !exec_buffer_is_elf(prog->main.data,
							prog->main.size);
	     depth++)
		ret = depth < EXEC_SHEBANG_MAX_DEPTH ?
			exec_script_step(prog, &name, argv) : -ELOOP;
	kfree(name);
	if (ret != 0)
		return ret;
	header = (elf64_header_t *)prog->main.data;
	if (!validate_elf_header(header, prog->main.size))
		return -ENOEXEC;
	prog->entry = elf_main_entry(header);
	prog->at_phdr = elf_compute_at_phdr(header, prog->main.data) +
			elf_main_bias(header);
	prog->at_base = elf_compute_load_base(header, prog->main.data) +
			elf_main_bias(header);
	return exec_load_interp(prog);
}

/* Map @prog and build its stack: the task is ready for its first instruction. */
static int exec_program_setup(process_t *proc, struct exec_program *prog,
			      const char *filename, char *const argv[],
			      char *const envp[])
{
	elf64_header_t *header = (elf64_header_t *)prog->main.data;
	int ret = elf_map_program(proc, prog);

	if (ret != 0)
		return ret;
	/* AT_ENTRY is the program's even when its interpreter runs first. */
	task_set_ip(&proc->task, elf_main_entry(header));
	ret = elf_setup_stack(proc, prog->argv ? prog->argv : argv, envp,
			      header, prog->at_phdr, prog->at_base, filename);
	task_set_ip(&proc->task, prog->entry);
	return ret;
}

/**
 * kexecve - Run the program @path in a new process
 *
 * Returns its PID or -errno; @argv and @envp may be NULL.
 */
int kexecve(const char *path, char *const argv[], char *const envp[])
{
	struct exec_program prog;
	process_t *process = NULL;
	int ret = exec_program_load(&prog, path, path, argv);

	if (ret == 0)
	{
		process = elf_create_process((elf64_header_t *)prog.main.data,
					     path);
		if (!process)
			ret = -ENOMEM;
	}
	if (ret == 0)
		ret = process_set_exe_path(process, prog.main.path);
	if (ret == 0)
		ret = exec_program_setup(process, &prog, path, argv, envp);
	exec_program_release(&prog);
	if (ret != 0)
	{
		klog_error_fmt("ELF", "kexecve %s: error %d", path, ret);
		if (process)
		{
			/* It never started: nothing else refers to it. */
			(void)process_remove_from_list(process);
			process_destroy(process);
			kfree(process);
		}
		return ret;
	}
	wake_up_new_task(process);
	return process->task.pid;
}

/*
 * Nothing of the caller is shared any more when this returns 0 (Linux
 * begin_new_exec()): no other thread, its own mm, handlers and descriptors.
 */
static int exec_unshare(process_t *proc)
{
	int ret = de_thread(proc);

	if (ret == 0 && mm_users(proc->mm) > 1)
		ret = exec_detach_shared_mm(proc);
	if (ret == 0)
		ret = process_signals_unshare(proc);
	if (ret == 0)
		ret = unshare_files(proc);
	return ret;
}

/* Empty the address space: no mapping, no heap, a fresh stack. */
static int exec_flush_mm(process_t *proc)
{
	struct mmap_region *region;
	int ret;

	sysv_shm_detach_process(proc);
	/* A reader of /proc on another CPU may have a reference to this mm. */
	mmap_write_lock(proc->mm);
	process_unmap_user_address_space(proc);
	while ((region = process_mmap_list(proc)) != NULL)
	{
		process_mm_set_mmap_list(proc, region->next);
		kfree(region);
	}
	process_set_heap_start(proc, 0);
	process_set_heap_end(proc, 0);
	process_set_stack_layout(proc, USER_STACK_TOP - USER_STACK_SIZE,
				 USER_STACK_SIZE);
	ret = map_user_region_in_directory(process_pgd(proc),
					   process_stack_start(proc),
					   process_stack_size(proc), PAGE_RW);
	mmap_write_unlock(proc->mm);
	return ret;
}

/* What a new image does not inherit (Linux flush_thread() and friends). */
static void exec_flush_thread(process_t *proc)
{
	process_tls_set(proc, 0);
	set_tls(0);
	fpu_flush_thread(&proc->task);
	task_set_user_segments(&proc->task);
	task_set_flags(&proc->task, task_initial_user_status());
	signals_reset_on_exec(proc);
}

int exec_replace_current(const char *path, const char *filename,
			 char *const argv[], char *const envp[])
{
	process_t *proc = process_get_current();
	struct exec_program prog;
	uint64_t brk;
	int ret = exec_program_load(&prog, path, filename, argv);

	if (ret == 0)
		ret = exec_unshare(proc);
	if (ret != 0)
	{
		exec_program_release(&prog);
		return ret;
	}

	/* The point of no return: a failure from here ends the task. */
	do_close_on_exec(proc->files);
	process_exe_path_replace(proc, prog.main.path);
	prog.main.path = NULL;
	ret = exec_flush_mm(proc);
	exec_flush_thread(proc);
	if (ret == 0)
	{
		brk = elf_compute_initial_brk((elf64_header_t *)prog.main.data,
					      prog.main.data);
		if (brk != 0)
			brk += elf_main_bias((elf64_header_t *)prog.main.data);
		process_set_heap_start(proc, brk);
		process_set_heap_end(proc, brk);
		/* Before the stack: AT_EUID and AT_SECURE say what it runs as. */
		exec_setid_commit(proc, &prog.setid);
		exec_set_comm(proc, filename);
		/* Linux clears PF_FORKNOEXEC here: setpgid(2) refuses it now. */
		proc->did_exec = 1;
		ret = exec_program_setup(proc, &prog, filename, argv, envp);
	}
	if (KTM_FAULT_HIT("exec.setup_stack"))
		ret = -ENOMEM;
	exec_program_release(&prog);
	return ret == 0 ? 0 : 1;
}
