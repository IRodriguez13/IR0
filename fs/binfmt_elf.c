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
#include <ir0/compat.h>
#include <ir0/copy_user.h>
#include <ir0/mm_struct.h>
#include <ir0/oops.h>
#include <ir0/process_domains.h>
#include <ir0/process_exit.h>
#include <ir0/random.h>
#include <ir0/cpu.h>
#include <ir0/cpu_info.h>
#include <ir0/signals.h>
#include <ir0/ktm/user_canary.h>
#include <ir0/paging.h>
#include <ir0/posix_timers.h>
#include <ir0/mm.h>
#include <ir0/tls.h>
#include <ir0/fpu.h>
#include <ir0/context.h>
#include <ir0/chmod.h>
#include <ir0/capability.h>
#include <ir0/cred.h>
#include <config.h>
#include <ir0/ktm/fault.h>
#include <ir0/vdso.h>
#include <ir0/sigtramp.h>
#include <ir0/errno.h>
#include <ir0/elf_loader.h>
#include <ir0/err.h>
#include <ir0/file.h>
#include <ir0/mman.h>
#include <ir0/overflow.h>
#include <asm-generic/setup.h>
#include <ir0/path_user.h>
#include <ir0/user_namespace.h>
#include <ir0/vma.h>
#include <linux/auxvec.h>
#include <linux/elf.h>
#include <errno.h>

#define EXEC_SHEBANG_MAX_DEPTH 5 /* Linux exec_binprm() */
#define EXEC_SHEBANG_LINE_MAX  127

/* The start of a file that says what it is (Linux BINPRM_BUF_SIZE). */
#define EXEC_HEAD_SIZE 256

/* Linux load_elf_phdrs(): the table is at most this long. */
#define ELF_PHDRS_MAX 65536U

#define ELF_AUXV_PAIRS 21
#define ELF_AT_RANDOM_BYTES 16

static int elf_stack_add_size(size_t *total, size_t add)
{
    if (!total || ir0_add_overflow(*total, add, total))
        return -E2BIG;
    return 0;
}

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

/* An ELF file to map, and what its headers say. */
struct exec_image
{
	struct file *file;
	int compat; /* a 32-bit file, its headers widened */
	struct elf64_hdr hdr;
	struct elf64_phdr *phdrs;
};

/* What is about to run, complete before the old image is touched. */
struct exec_program
{
	struct exec_image main;
	struct exec_image interp; /* its PT_INTERP; no file without one */
	struct exec_setid setid;
	char *path;  /* of the program, no symlink */
	char **argv; /* a script's; NULL: the caller's */
	/* Set when it is mapped. */
	uint64_t at_phdr;
	uint64_t at_base;
	uint64_t at_entry;
	uint64_t entry;
};

/* Linux elf_read(): all of it, or an error. */
static int exec_read(struct file *file, void *buf, size_t size, uint64_t off)
{
	size_t done = 0;

	while (done < size)
	{
		int n = vfs_pread(file_vfs(file), (char *)buf + done, size - done,
				  (off_t)(off + done));

		if (n <= 0)
			return n < 0 ? n : -EIO;
		done += (size_t)n;
	}
	return 0;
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

/* The program headers of a 32-bit file, as the 64-bit ones of @image. */
static int elf32_read_phdrs(struct exec_image *image)
{
	size_t size = (size_t)image->hdr.e_phnum * sizeof(struct elf32_phdr);
	uint8_t *raw __free(kfree) = kmalloc(size);
	int ret;

	if (!raw)
		return -ENOMEM;
	ret = exec_read(image->file, raw, size, image->hdr.e_phoff);
	if (ret != 0)
		return ret;
	ret = elf32_widen_phdrs(raw, size, (uint8_t *)image->phdrs,
				(size_t)image->hdr.e_phnum *
					sizeof(struct elf64_phdr));
	return ret < 0 ? ret : 0;
}

/* 0 when this CPU runs @hdr, of a file of the class of @image. */
static int elf_check_arch(const struct exec_image *image,
			  const struct elf64_hdr *hdr)
{
	return (image->compat ? compat_elf_check_arch(hdr->e_machine) :
				elf_machine_supported(hdr->e_machine)) ?
		       0 : -ENOEXEC;
}

/* Read the headers of @image. -ENOEXEC when it is nothing this CPU runs. */
static int elf_read_headers(struct exec_image *image)
{
	struct elf64_hdr *hdr = &image->hdr;
	uint8_t raw[sizeof(*hdr)];
	size_t size;
	int ret = exec_read(image->file, raw, sizeof(raw), 0);

	if (ret != 0)
		return ret;
	if (memcmp(raw, ELFMAG, SELFMAG) != 0)
		return -ENOEXEC;
	image->compat = raw[EI_CLASS] == ELFCLASS32;
	if (image->compat)
		ret = elf32_widen_ehdr(raw, sizeof(raw), (uint8_t *)hdr,
				       sizeof(*hdr));
	else if (raw[EI_CLASS] == ELFCLASS64)
		memcpy(hdr, raw, sizeof(*hdr));
	else
		return -ENOEXEC;
	if (ret < 0)
		return ret;
	if ((hdr->e_type != ET_EXEC && hdr->e_type != ET_DYN) ||
	    elf_check_arch(image, hdr) != 0 ||
	    hdr->e_phentsize != sizeof(struct elf64_phdr))
		return -ENOEXEC;
	size = (size_t)hdr->e_phnum * sizeof(struct elf64_phdr);
	if (size == 0 || size > ELF_PHDRS_MAX)
		return -ENOEXEC;
	image->phdrs = kmalloc(size);
	if (!image->phdrs)
		return -ENOMEM;
	ret = image->compat ? elf32_read_phdrs(image) :
			      exec_read(image->file, image->phdrs, size,
					hdr->e_phoff);
	return ret == 0 || ret == -ENOMEM ? ret : -ENOEXEC;
}

static uint64_t elf_page_down(uint64_t va)
{
	return va & ~(uint64_t)(PAGE_SIZE_4KB - 1);
}

static uint64_t elf_page_up(uint64_t va)
{
	return elf_page_down(va + PAGE_SIZE_4KB - 1);
}

/* Zero the page that holds @va from there on: the file's bytes end there. */
static int elf_pad_zero(process_t *p, uint64_t va)
{
	uint64_t page = elf_page_down(va);

	if (va == page)
		return 0;
	if (mm_populate(p, page, page + PAGE_SIZE_4KB, 1) != 0)
		return -EFAULT;
	memset((char *)phys_to_virt(mm_pte_phys(*paging_get_pte(process_pgd(p),
								page))) +
		       (va - page),
	       0, PAGE_SIZE_4KB - (va - page));
	return 0;
}

/*
 * Map one PT_LOAD at its address plus @bias (Linux elf_load()): the pages of
 * the file, then zeros for what is longer in memory.
 */
static int elf_map_segment(process_t *p, struct file *file,
			   const struct elf64_phdr *ph, uint64_t bias)
{
	uint64_t va = ph->p_vaddr + bias;
	uint64_t page = elf_page_down(va);
	uint64_t file_end = va + ph->p_filesz;
	uint64_t mem_end = va + ph->p_memsz;
	uint64_t mapped = ph->p_filesz ? elf_page_up(file_end) : page;
	int prot = ((ph->p_flags & PF_R) ? PROT_READ : 0) |
		   ((ph->p_flags & PF_W) ? PROT_WRITE : 0) |
		   ((ph->p_flags & PF_X) ? PROT_EXEC : 0);
	long ret;

	if (ph->p_filesz > ph->p_memsz || mem_end < va ||
	    elf_page_up(mem_end) < mem_end ||
	    (ph->p_offset - va) % PAGE_SIZE_4KB != 0)
		return -EINVAL;
	if (ph->p_filesz)
	{
		ret = mm_mmap_region(p, file, page, mapped - page, prot,
				     MAP_PRIVATE | MAP_FIXED,
				     ph->p_offset / PAGE_SIZE_4KB);
		if (ret < 0)
			return (int)ret;
	}
	if (elf_page_up(mem_end) > mapped)
	{
		ret = mm_mmap_region(p, NULL, mapped,
				     elf_page_up(mem_end) - mapped, prot,
				     MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED, 0);
		if (ret < 0)
			return (int)ret;
	}
	if (ph->p_filesz && mem_end > file_end && (prot & PROT_WRITE))
		return elf_pad_zero(p, file_end);
	return 0;
}

/* The pages @image takes in memory, before its bias. */
static void elf_extent(const struct exec_image *image, uint64_t *start,
		       uint64_t *end)
{
	unsigned int i;

	*start = UINT64_MAX;
	*end = 0;
	for (i = 0; i < image->hdr.e_phnum; i++)
	{
		const struct elf64_phdr *ph = &image->phdrs[i];

		if (ph->p_type != PT_LOAD || ph->p_memsz == 0)
			continue;
		if (elf_page_down(ph->p_vaddr) < *start)
			*start = elf_page_down(ph->p_vaddr);
		if (elf_page_up(ph->p_vaddr + ph->p_memsz) > *end)
			*end = elf_page_up(ph->p_vaddr + ph->p_memsz);
	}
}

static int elf_map_image(process_t *p, const struct exec_image *image,
			 uint64_t bias)
{
	unsigned int i;
	int ret = 0;

	for (i = 0; i < image->hdr.e_phnum && ret == 0; i++)
	{
		if (image->phdrs[i].p_type == PT_LOAD && image->phdrs[i].p_memsz)
			ret = elf_map_segment(p, image->file, &image->phdrs[i],
					      bias);
	}
	return ret;
}

/* Where the program headers of @image are in memory, or 0. */
static uint64_t elf_phdr_address(const struct exec_image *image, uint64_t bias)
{
	uint64_t phoff = image->hdr.e_phoff;
	unsigned int i;

	for (i = 0; i < image->hdr.e_phnum; i++)
	{
		const struct elf64_phdr *ph = &image->phdrs[i];

		if (ph->p_type == PT_LOAD && ph->p_offset <= phoff &&
		    phoff < ph->p_offset + ph->p_filesz)
			return phoff - ph->p_offset + ph->p_vaddr + bias;
	}
	return 0;
}

/* The code and data of @image in memory, as Linux load_elf_binary(). */
static void elf_set_layout(struct mm_layout *layout,
			   const struct exec_image *image, uint64_t bias)
{
	unsigned int i;

	memset(layout, 0, sizeof(*layout));
	layout->start_code = UINT64_MAX;
	for (i = 0; i < image->hdr.e_phnum; i++)
	{
		const struct elf64_phdr *ph = &image->phdrs[i];
		uint64_t start = ph->p_vaddr + bias;
		uint64_t end = start + ph->p_filesz;

		if (ph->p_type != PT_LOAD || ph->p_memsz == 0)
			continue;
		if ((ph->p_flags & PF_X) && start < layout->start_code)
			layout->start_code = start;
		if ((ph->p_flags & PF_X) && end > layout->end_code)
			layout->end_code = end;
		if (start > layout->start_data)
			layout->start_data = start;
		if (end > layout->end_data)
			layout->end_data = end;
	}
}

/*
 * Map the program and its interpreter into the empty address space of @p,
 * with mmap_lock held. The heap starts after the program.
 */
static int elf_map_program(process_t *p, struct exec_program *prog)
{
	const struct exec_image *image = &prog->main;
	uint64_t base = image->compat ? COMPAT_ELF_ET_DYN_BASE :
					IR0_ARCH_ELF_ET_DYN_BASE;
	uint64_t bias = image->hdr.e_type == ET_DYN ? base : 0;
	uint64_t start;
	uint64_t end;
	int ret = elf_map_image(p, image, bias);

	if (ret != 0)
		return ret;
	elf_extent(image, &start, &end);
	process_set_heap_start(p, end + bias);
	process_set_heap_end(p, end + bias);
	elf_set_layout(&p->mm->layout, image, bias);
	prog->at_phdr = elf_phdr_address(image, bias);
	prog->at_entry = image->hdr.e_entry + bias;
	prog->entry = prog->at_entry;
	image = &prog->interp;
	if (!image->file)
		return 0;
	bias = 0;
	elf_extent(image, &start, &end);
	if (image->hdr.e_type == ET_DYN && end > start)
	{
		/* Linux load_elf_interp(): where mmap(NULL) would put it. */
		bias = mm_pick_free_va_topdown(p, end - start);
		if (!bias)
			return -ENOMEM;
		bias -= start;
	}
	ret = elf_map_image(p, image, bias);
	prog->at_base = bias;
	prog->entry = image->hdr.e_entry + bias;
	if (ret == 0)
		klog_debug("ELF", "PT_INTERP_OK");
	return ret;
}

/* Dummy entry: spawn() needs a function pointer; ELF overwrites the IP. */
static void elf_dummy_entry(void)
{
    /* This should never be called as we override the task IP */
    panic("ELF dummy entry should never be called :)");
}

/* A user task that has not started: its program is mapped and entered later. */
static process_t *elf_create_process(const char *path)
{
	const char *name = strrchr(path, '/');
	process_t *process = create_task(elf_dummy_entry, name ? name + 1 : path,
					 USER_MODE);

	if (!process)
		return NULL;
	task_set_user_segments(&process->task);
	task_set_flags(&process->task, task_initial_user_status());
	return process;
}

static void exec_set_comm(process_t *proc, const char *filename)
{
	const char *name = strrchr(filename, '/');

	set_task_comm(proc, name ? name + 1 : filename);
}

/* Write @value as a word of the program: @word bytes of it. */
static int elf_put_word(address_space_root_t root, uint64_t va, uint64_t value,
			size_t word)
{
	return copy_to_user_mm(root, va, &value, word);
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
                           const struct exec_program *prog, const char *filename)
{
    const size_t word = prog->main.compat ? sizeof(compat_uptr_t) :
                                            sizeof(uint64_t);
    const char *platform = prog->main.compat ? COMPAT_ELF_PLATFORM :
                                               get_arch_uname_machine();
    int vdso_ok;

    if (!process || process->mode != USER_MODE)
        return -1;

    /* The vDSO and the trampoline are code of the kernel's own ABI. */
    vdso_ok = !prog->main.compat && vdso_map(process) == 0;
    if (!vdso_ok && !prog->main.compat)
    {
        klog_debug("ELF", "vDSO map failed (continuing without AT_SYSINFO_EHDR)");
    }
    /* -ENOSYS: the ISA requires SA_RESTORER (x86-64), nothing to map. */
    if (!prog->main.compat && sigtramp_map(process) < 0 && sigtramp_addr() != 0)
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
    
    if (elf_stack_add_size(&strings_size, strlen(filename) + 1) != 0 ||
        elf_stack_add_size(&strings_size,
                           strlen(platform) + 1) != 0)
        return -E2BIG;

    /* Total size: argc slot + argv[] + envp[] + auxv[] + strings + alignment */
    stack_size = word;
    if (elf_stack_add_size(&stack_size,
                           (size_t)(argc + 1) * word) != 0 ||
        elf_stack_add_size(&stack_size,
                           (size_t)(envc + 1) * word) != 0 ||
        elf_stack_add_size(&stack_size,
                           (size_t)ELF_AUXV_PAIRS * 2 * word) != 0 ||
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
    uint64_t platform_ptr;
    address_space_root_t root = process_pgd(process);

    stack_base &= ~0xFULL;

    /* The copies below reach a task that has not run only in mapped pages. */
    mmap_write_lock(process->mm);
    if (mm_populate(process, elf_page_down(stack_base), stack_top, 1) != 0)
    {
        mmap_write_unlock(process->mm);
        kfree(argv_ptrs);
        kfree(envp_ptrs);
        return -ENOMEM;
    }
    mmap_write_unlock(process->mm);

    argc_slot = stack_base;
    argv_array = argc_slot + word;
    envp_array = argv_array + (argc + 1) * word;
    auxv_base = envp_array + (envc + 1) * word;
    random_base = auxv_base + ELF_AUXV_PAIRS * 2 * word;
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
    process->mm->layout.start_stack = argc_slot;
    process->mm->layout.arg_start = strings_base;
    process->mm->layout.arg_end = current_string_ptr;
    process->mm->layout.env_start = current_string_ptr;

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
    process->mm->layout.env_end = current_string_ptr;

    if (copy_to_user_mm(root, current_string_ptr, filename,
                        strlen(filename) + 1) != 0)
    {
        kfree(argv_ptrs);
        kfree(envp_ptrs);
        return -1;
    }
    /* Linux ELF_PLATFORM, after the name: what uname(2) calls the machine. */
    platform_ptr = current_string_ptr + strlen(filename) + 1;
    if (copy_to_user_mm(root, platform_ptr, platform,
                        strlen(platform) + 1) != 0)
    {
        kfree(argv_ptrs);
        kfree(envp_ptrs);
        return -1;
    }

    /* argc at [RSP+0] per SysV ABI process entry stack contract. */
    {
        if (elf_put_word(root, argc_slot, (uint64_t)argc, word) != 0)
        {
            kfree(argv_ptrs);
            kfree(envp_ptrs);
            return -1;
        }
    }

    /* argv[] */
    for (int i = 0; i < argc; i++)
    {
        if (elf_put_word(root, argv_array + (size_t)i * word,
                         argv_ptrs[i], word) != 0)
        {
            kfree(argv_ptrs);
            kfree(envp_ptrs);
            return -1;
        }
    }

    {
        if (elf_put_word(root, argv_array + (size_t)argc * word, 0,
                         word) != 0)
        {
            kfree(argv_ptrs);
            kfree(envp_ptrs);
            return -1;
        }
    }

    /* envp[] */
    for (int i = 0; i < envc; i++)
    {
        if (elf_put_word(root, envp_array + (size_t)i * word,
                         envp_ptrs[i], word) != 0)
        {
            kfree(argv_ptrs);
            kfree(envp_ptrs);
            return -1;
        }
    }

    {
        if (elf_put_word(root, envp_array + (size_t)envc * word, 0,
                         word) != 0)
        {
            kfree(argv_ptrs);
            kfree(envp_ptrs);
            return -1;
        }
    }

    /* 16-byte AT_RANDOM seed on stack */
    {
        uint8_t random_seed[ELF_AT_RANDOM_BYTES];

        get_random_bytes(random_seed, sizeof(random_seed));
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
            { AT_PHDR, prog->at_phdr },
            { AT_PHENT, prog->main.compat ? sizeof(struct elf32_phdr) :
                                            sizeof(struct elf64_phdr) },
            { AT_PHNUM, prog->main.hdr.e_phnum },
            { AT_UID, from_kuid_munged(process->user_ns, process->uid) },
            { AT_EUID, from_kuid_munged(process->user_ns, process->euid) },
            { AT_GID, from_kgid_munged(process->user_ns, process->gid) },
            { AT_EGID, from_kgid_munged(process->user_ns, process->egid) },
            { AT_CLKTCK, USER_HZ },
            { AT_SECURE, at_secure },
            { AT_FLAGS, 0 },
            { AT_RANDOM, random_base },
            { AT_PAGESZ, 4096 },
            { AT_BASE, prog->at_base },
            { AT_ENTRY, prog->at_entry },
            { AT_SYSINFO_EHDR, at_vdso },
            { AT_EXECFN, current_string_ptr },
            { AT_MINSIGSTKSZ, signal_min_stack() },
            { AT_HWCAP, elf_hwcap() },
            { AT_HWCAP2, elf_hwcap2() },
            { AT_PLATFORM, platform_ptr },
            { AT_NULL, 0 },
        };
        size_t i;

        /* Linux mm->saved_auxv: what NT_AUXV of a core dump reports. */
        _Static_assert(ELF_AUXV_PAIRS <= MM_SAVED_AUXV_PAIRS,
                       "saved_auxv holds the whole auxv");
        if (process->mm)
            memcpy(process->mm->saved_auxv, auxv, sizeof(auxv));
        for (i = 0; i < ELF_AUXV_PAIRS; i++)
        {
            uint64_t pair = auxv_base + i * 2 * word;

            if (elf_put_word(root, pair, auxv[i].a_type, word) != 0 ||
                elf_put_word(root, pair + word, auxv[i].a_val, word) != 0)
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
    /*
     * The task's ip/sp also hold its kernel context while it is switched
     * out, and the rest of execve may sleep: execve enters the image from
     * here (exec_enter()), which no switch touches.
     */
    syscall_frame_set_sp(&process->syscall_frame, argc_slot);
    task_set_frame_pointer(&process->task, argc_slot);

    /* i386 starts with them at 0: EDX is a function for its atexit(). */
    /* SysV entry: arg0=argc, arg1=argv, arg2=envp (x86 rdi/rsi/rdx, ARM x0/x1/x2). */
    if (!prog->main.compat)
    {
        task_set_arg0(&process->task, (uint64_t)argc);
        task_set_arg1(&process->task, argv_array);
        task_set_arg2(&process->task, envp_array);
    }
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
	/* Linux bprm_fill_uid(): ids the task's user namespace does not have. */
	if (from_kuid(proc->user_ns, st.st_uid) == UINT32_MAX ||
	    from_kgid(proc->user_ns, st.st_gid) == UINT32_MAX)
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
	uint64_t flags;

	/* Nobody attaches as the old user to a task that has the new ids. */
	flags = process_registry_lock();
	old_euid = proc->euid;
	old_egid = proc->egid;

	if (setid->raise_uid)
		proc->euid = setid->new_euid;
	if (setid->raise_gid)
		proc->egid = setid->new_egid;

	cap_bprm_creds_from_file(proc, old_euid, old_egid);
	process_registry_unlock(flags);
	proc->at_secure = (proc->uid != proc->euid || proc->gid != proc->egid);
}

static void exec_image_release(struct exec_image *image)
{
	if (image->file)
		fput(image->file);
	kfree(image->phdrs);
	memset(image, 0, sizeof(*image));
}

static void exec_program_release(struct exec_program *prog)
{
	exec_image_release(&prog->main);
	/* Only the program itself stays closed to writers, as on Linux. */
	if (prog->interp.file)
		vfs_allow_write(file_vfs(prog->interp.file));
	exec_image_release(&prog->interp);
	exec_release_string_vector(prog->argv);
	kfree(prog->argv);
	kfree(prog->path);
	prog->argv = NULL;
	prog->path = NULL;
}

static int exec_open(const char *path, struct file **file)
{
	struct file *f = alloc_empty_file(IR0_O_RDONLY);
	struct vfs_file *vf;
	int ret;

	if (IS_ERR(f))
		return (int)PTR_ERR(f);
	ret = vfs_open_exec(path, &vf);
	if (ret != 0)
	{
		file_free(f);
		return ret;
	}
	f->private_data = vf;
	*file = f;
	return 0;
}

/* The same of a file the program names: from the caller's root and cwd. */
static int exec_open_named(const char *name, struct file **file)
{
	char *path __free(kfree) = kmalloc(IR0_VFS_PATH_MAX);
	int ret;

	if (!path)
		return -ENOMEM;
	ret = ir0_resolve_kpath_at(NULL, name, path, IR0_VFS_PATH_MAX);
	return ret != 0 ? ret : exec_open(path, file);
}

/*
 * prog->main is a script that starts with the @size bytes of @head: open its
 * interpreter in its place and put the interpreter, its argument and *@name in
 * front of the arguments. *@name is a heap string, replaced by the
 * interpreter's.
 */
static int exec_script_step(struct exec_program *prog, const char *head,
			    size_t size, char **name, char *const argv[])
{
	char interp[EXEC_SHEBANG_LINE_MAX + 1];
	char iarg[EXEC_SHEBANG_LINE_MAX + 1];
	char **next;
	char *next_name;
	int ret = exec_parse_shebang_line(head, size, interp, sizeof(interp),
					  iarg, sizeof(iarg));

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
	exec_image_release(&prog->main);
	return exec_open_named(interp, &prog->main.file);
}

/* Open the program at @path, or the interpreter it leads to as a script. */
static int exec_open_program(struct exec_program *prog, const char *path,
			     const char *filename, char *const argv[])
{
	char head[EXEC_HEAD_SIZE];
	char *name = exec_strdup_kern(filename);
	int depth = 0;
	int ret = name ? exec_open(path, &prog->main.file) : -ENOMEM;

	while (ret == 0)
	{
		int n = vfs_pread(file_vfs(prog->main.file), head, sizeof(head), 0);

		if (n < 0)
			ret = n;
		if (n < 0 || exec_buffer_is_elf(head, (size_t)n))
			break;
		ret = depth++ < EXEC_SHEBANG_MAX_DEPTH ?
			exec_script_step(prog, head, (size_t)n, &name, argv) :
			-ELOOP;
	}
	kfree(name);
	return ret;
}

/* Open the interpreter that PT_INTERP of the program names, if it does. */
static int exec_open_interp(struct exec_program *prog)
{
	const struct elf64_phdr *ph = prog->main.phdrs;
	const struct elf64_phdr *end = ph + prog->main.hdr.e_phnum;
	char *path __free(kfree) = NULL;
	int ret;

	while (ph < end && ph->p_type != PT_INTERP)
		ph++;
	if (ph == end)
		return 0;
	if (ph->p_filesz < 2 || ph->p_filesz > IR0_VFS_PATH_MAX)
		return -ENOEXEC;
	path = kmalloc((size_t)ph->p_filesz);
	if (!path)
		return -ENOMEM;
	ret = exec_read(prog->main.file, path, (size_t)ph->p_filesz,
			ph->p_offset);
	if (ret != 0)
		return ret;
	if (path[ph->p_filesz - 1] != '\0')
		return -ENOEXEC;
	ret = exec_open_named(path, &prog->interp.file);
	if (ret != 0)
		return ret;
	ret = elf_read_headers(&prog->interp);
	if (ret == 0 && prog->interp.compat != prog->main.compat)
		ret = -ENOEXEC;
	return ret == -ENOEXEC ? -ELIBBAD : ret;
}

/*
 * Open the program at @path, which the caller named @filename, with all it
 * needs. Every error an execve(2) returns over its files is found here.
 * exec_program_release() frees @prog either way.
 */
static int exec_program_load(struct exec_program *prog, const char *path,
			     const char *filename, char *const argv[])
{
	int ret;

	memset(prog, 0, sizeof(*prog));
	if (KTM_FAULT_HIT("exec.read_file"))
		return -ENOMEM;
	ret = exec_open_program(prog, path, filename, argv);
	if (ret == 0)
		ret = elf_read_headers(&prog->main);
	if (ret == 0)
		ret = exec_open_interp(prog);
	if (ret != 0)
		return ret;
	exec_setid_collect(file_vfs(prog->main.file), &prog->setid);
	prog->path = exec_strdup_kern(file_path(prog->main.file));
	return prog->path ? 0 : -ENOMEM;
}

/* Empty the address space for @image: no mapping, no heap, a fresh stack. */
static int exec_flush_mm(process_t *proc, const struct exec_image *image)
{
	uint64_t stack_top = image->compat ? COMPAT_TASK_SIZE : USER_STACK_TOP;
	struct file *old;
	long ret;

	/* A reader of /proc on another CPU may have a reference to this mm. */
	mmap_write_lock(proc->mm);
	(void)process_unmap_user_pages_all(process_pgd(proc));
	vma_free_list(process_mmap_list(proc));
	process_mm_set_mmap_list(proc, NULL);
	old = proc->mm->exe_file;
	proc->mm->exe_file = get_file(image->file);
	proc->mm->task_size = image->compat ? COMPAT_TASK_SIZE :
					      mm_user_va_end();
	process_set_heap_start(proc, 0);
	process_set_heap_end(proc, 0);
	process_set_stack_layout(proc, stack_top - USER_STACK_SIZE,
				 USER_STACK_SIZE);
	ret = mm_mmap_region(proc, NULL, process_stack_start(proc),
			     process_stack_size(proc), PROT_READ | PROT_WRITE,
			     MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED, 0);
	mmap_write_unlock(proc->mm);
	if (old)
		fput(old);
	return ret < 0 ? (int)ret : 0;
}

/* Map @prog and build its stack: the task is ready for its first instruction. */
static int exec_program_setup(process_t *proc, struct exec_program *prog,
			      const char *filename, char *const argv[],
			      char *const envp[])
{
	int ret;

	set_personality(proc, prog->main.compat);
	mmap_write_lock(proc->mm);
	ret = elf_map_program(proc, prog);
	mmap_write_unlock(proc->mm);
	if (ret != 0)
		return ret;
	task_set_ip(&proc->task, prog->entry);
	syscall_frame_set_ip(&proc->syscall_frame, prog->entry);
	return elf_setup_stack(proc, prog->argv ? prog->argv : argv, envp, prog,
			       filename);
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
		process = elf_create_process(path);
		if (!process)
			ret = -ENOMEM;
	}
	if (ret == 0)
		ret = process_set_exe_path(process, prog.path);
	if (ret == 0)
		ret = exec_flush_mm(process, &prog.main);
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

	if (ret == 0)
		exec_mm_release(proc);
	if (ret == 0 && mm_users(proc->mm) > 1)
		ret = exec_detach_shared_mm(proc);
	if (ret == 0)
		ret = process_signals_unshare(proc);
	/* Linux begin_new_exec(): the POSIX timers go; the itimers stay. */
	if (ret == 0)
		posix_timers_exit(proc->signal);
	if (ret == 0)
		ret = unshare_files(proc);
	return ret;
}

/* What a new image does not inherit (Linux flush_thread() and friends). */
static void exec_flush_thread(process_t *proc)
{
	process_tls_set(proc, 0);
	set_tls(0);
	tls_flush_thread(&proc->task);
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
	process_exe_path_replace(proc, prog.path);
	prog.path = NULL;
	ret = exec_flush_mm(proc, &prog.main);
	exec_flush_thread(proc);
	if (ret == 0)
	{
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
