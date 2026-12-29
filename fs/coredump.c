/**
 * IR0 Kernel — Core system software
 * Copyright (C) 2026  Iván Rodriguez
 *
 * This file is part of the IR0 Operating System.
 * Distributed under the terms of the GNU General Public License v3.0.
 * See the LICENSE file in the project root for full license information.
 *
 * File: coredump.c
 * Description: ELF core dumps (Linux fs/coredump.c do_coredump() and
 *              fs/binfmt_elf.c elf_core_dump(), core(5)). The dying task
 *              writes its own core: an ELF header, one PT_NOTE (NT_PRSTATUS,
 *              NT_PRPSINFO, NT_AUXV, NT_FILE, NT_PRFPREG) and one PT_LOAD per
 *              mapping, its contents chosen by the default coredump_filter.
 *              That of a 32-bit program is an ELF of 32 bits with the notes
 *              of its ABI (Linux fs/compat_binfmt_elf.c).
 */

/* SPDX-License-Identifier: GPL-3.0-only */

#include <ir0/coredump.h>
#include <ir0/compat.h>
#include <ir0/process.h>
#include <ir0/signals.h>
#include <ir0/signal_irq.h>
#include <ir0/copy_user.h>
#include <ir0/paging.h>
#include <ir0/kmem.h>
#include <ir0/clock.h>
#include <ir0/cred.h>
#include <ir0/path_user.h>
#include <ir0/regset.h>
#include <ir0/mman.h>
#include <ir0/mm_struct.h>
#include <ir0/open_flags.h>
#include <ir0/spinlock.h>
#include <ir0/utimens.h>
#include <ir0/errno.h>
#include <ir0/user_namespace.h>
#include <ir0/vma.h>
#include <fs/vfs.h>
#include <string.h>

/* Linux CORENAME_MAX_SIZE. */
#define CORENAME_MAX 128
#define CORE_PAGE 4096ULL
#define CORE_MAX_VMAS 128
#define CORE_NOTES_MAX 8192

#define ET_CORE 4
#define ELF_EV_CURRENT 1
#define PT_LOAD 1
#define PT_NOTE 4
#define PF_X 1U
#define PF_W 2U
#define PF_R 4U
#define NT_PRSTATUS 1
#define NT_PRPSINFO 3
#define NT_AUXV 6
#define NT_FILE 0x46494c45

#define ELF64_EHDR_SIZE 64
#define ELF64_PHDR_SIZE 56
#define ELF32_EHDR_SIZE 52
#define ELF32_PHDR_SIZE 32
/* struct elf_prstatus: what goes before the registers, on LP64. */
#define PRSTATUS_COMMON_MAX 112
#define PRSTATUS_LONGS 16
/* struct elf_prpsinfo. */
#define PRPSINFO_MAX 136
#define PRPSINFO_FNAME 16
#define PRPSINFO_ARGS 80

/* Linux MMF_DUMP_FILTER_DEFAULT: anon private/shared, ELF headers, hugetlb. */
#define MMF_DUMP_ANON_PRIVATE 0x01U
#define MMF_DUMP_ANON_SHARED 0x02U
#define MMF_DUMP_MAPPED_PRIVATE 0x04U
#define MMF_DUMP_MAPPED_SHARED 0x08U
#define MMF_DUMP_ELF_HEADERS 0x10U
#define MMF_DUMP_FILTER_DEFAULT 0x33U

/* Linux core_pattern default; core_uses_pid stays 0. */
static char core_pattern[CORENAME_MAX] = "core";
static ir0_spinlock_t core_pattern_lock = IR0_SPINLOCK_INIT(IR0_LOCK_SUBSYS);

/* The notes of a thread that ended before the core was written. */
struct core_thread
{
	struct core_thread *next;
	size_t len;
	uint8_t notes[];
};

/* One mapping of the dying task. @file: NULL for memory without a name. */
struct core_vma
{
	uint64_t start;
	uint64_t end;
	uint64_t dump;
	uint64_t pgoff;
	uint32_t flags;
	const struct file *file;
};

struct core_dump
{
	struct vfs_file *file;
	uint64_t pos;
	uint64_t written;
	uint64_t limit;
	int truncated;
	/* The program is of the 32-bit ABI, and so is its core. */
	int compat;
};

int sig_kernel_coredump(int sig)
{
	return sig == SIGQUIT || sig == SIGILL || sig == SIGTRAP ||
	       sig == SIGABRT || sig == SIGBUS || sig == SIGFPE ||
	       sig == SIGSEGV || sig == SIGXCPU || sig == SIGXFSZ ||
	       sig == SIGSYS;
}

static void core_pattern_copy(char *out)
{
	unsigned long flags = ir0_spin_lock_irqsave(&core_pattern_lock);

	memcpy(out, core_pattern, CORENAME_MAX);
	ir0_spin_unlock_irqrestore(&core_pattern_lock, flags);
}

int proc_sys_kernel_core_pattern_read(char *buf, size_t count)
{
	char pattern[CORENAME_MAX];
	int n;

	if (!buf || count == 0)
		return -EINVAL;
	core_pattern_copy(pattern);
	n = snprintf(buf, count, "%s\n", pattern);
	return (n < 0 || (size_t)n >= count) ? (int)count - 1 : n;
}

/*
 * Linux proc_dostring_coredump(): the value up to the first newline. A pipe
 * handler ("|program") is not supported: it is refused, so the pattern
 * keeps naming a file.
 */
int proc_sys_kernel_core_pattern_write(const char *buf, size_t count)
{
	unsigned long flags;
	size_t len = 0;

	if (!buf)
		return -EINVAL;
	while (len < count && buf[len] != '\n' && buf[len] != '\0')
		len++;
	if (len >= CORENAME_MAX)
		return -EINVAL;
	if (len > 0 && buf[0] == '|')
		return -EINVAL;
	flags = ir0_spin_lock_irqsave(&core_pattern_lock);
	memcpy(core_pattern, buf, len);
	core_pattern[len] = '\0';
	ir0_spin_unlock_irqrestore(&core_pattern_lock, flags);
	return (int)count;
}

/* Linux format_corename() for %% %p %P %i %I %u %g %s %t %e. */
static int core_format_name(char *out, size_t size, const process_t *p, int sig)
{
	char pattern[CORENAME_MAX];
	const char *pat = pattern;
	size_t len = 0;

	core_pattern_copy(pattern);
	for (; *pat && len + 1 < size; pat++)
	{
		char num[24];
		const char *add = num;

		num[0] = '\0';
		if (*pat != '%')
		{
			out[len++] = *pat;
			continue;
		}
		switch (*++pat)
		{
		case '\0':
			pat--;
			continue;
		case '%':
			add = "%";
			break;
		case 'p':
		case 'P':
			snprintf(num, sizeof(num), "%d", (int)p->tgid);
			break;
		case 'i':
		case 'I':
			snprintf(num, sizeof(num), "%d", (int)p->task.pid);
			break;
		case 'u':
			snprintf(num, sizeof(num), "%u", (unsigned)p->uid);
			break;
		case 'g':
			snprintf(num, sizeof(num), "%u", (unsigned)p->gid);
			break;
		case 's':
			snprintf(num, sizeof(num), "%d", sig);
			break;
		case 't':
			snprintf(num, sizeof(num), "%llu",
				 (unsigned long long)clock_get_current_time());
			break;
		case 'e':
			add = p->comm;
			break;
		default:
			/* Linux drops an unknown specifier. */
			break;
		}
		for (; *add && len + 1 < size; add++)
			out[len++] = (*add == '/') ? '!' : *add;
	}
	out[len] = '\0';
	return len ? 0 : -EINVAL;
}

static int core_emit(struct core_dump *cd, const void *buf, size_t n)
{
	if (cd->truncated)
		return -1;
	/* Linux __dump_emit(): RLIMIT_CORE bounds the bytes written. */
	if (cd->written + n > cd->limit ||
	    vfs_pwrite(cd->file, buf, n, (off_t)cd->pos) != (int)n)
	{
		cd->truncated = 1;
		return -1;
	}
	cd->pos += n;
	cd->written += n;
	return 0;
}

static void put16(uint8_t *p, uint16_t v)
{
	memcpy(p, &v, sizeof(v));
}

static void put32(uint8_t *p, uint32_t v)
{
	memcpy(p, &v, sizeof(v));
}

/* A long of the program at @p; what comes after it. */
static uint8_t *put_long(uint8_t *p, uint64_t v, int compat)
{
	const size_t n = compat ? sizeof(uint32_t) : sizeof(uint64_t);

	memcpy(p, &v, n);
	return p + n;
}

/* Append one note of @owner, 4 to 7 letters, to @buf at *@off. */
static void core_note_of(uint8_t *buf, size_t *off, const char *owner,
			 uint32_t type, const void *desc, size_t len)
{
	uint8_t *n = buf + *off;

	if (*off + 20 + ((len + 3) & ~(size_t)3) > CORE_NOTES_MAX)
		return;
	put32(n, (uint32_t)strlen(owner) + 1);
	put32(n + 4, (uint32_t)len);
	put32(n + 8, type);
	memset(n + 12, 0, 8);
	memcpy(n + 12, owner, strlen(owner));
	memcpy(n + 20, desc, len);
	memset(n + 20 + len, 0, ((len + 3) & ~(size_t)3) - len);
	*off += 20 + ((len + 3) & ~(size_t)3);
}

static void core_note(uint8_t *buf, size_t *off, uint32_t type,
		      const void *desc, size_t len)
{
	core_note_of(buf, off, "CORE", type, desc, len);
}

static uint8_t *core_timeval(uint8_t *p, uint64_t ticks, int compat)
{
	uint64_t us = jiffies_to_usecs(ticks);

	p = put_long(p, us / 1000000ULL, compat);
	return put_long(p, us % 1000000ULL, compat);
}

/* NT_PRSTATUS: struct elf_prstatus of thread @p; 0 without memory. */
static size_t core_prstatus(uint8_t *pr, process_t *p, int sig, int compat)
{
	const struct user_regset *gregs = user_regset_view(compat)->regsets;
	uint8_t *at = pr + PRSTATUS_LONGS;
	int n;

	memset(pr, 0, PRSTATUS_COMMON_MAX + USER_REGSET_MAX + 8);
	put32(pr, (uint32_t)sig);
	put16(pr + 12, (uint16_t)sig);
	at = put_long(at, p->signal_pending, compat);
	at = put_long(at, p->signal_mask, compat);
	put32(at, (uint32_t)p->task.pid);
	put32(at + 4, (uint32_t)p->ppid);
	put32(at + 8, (uint32_t)p->pgid);
	put32(at + 12, (uint32_t)p->sid);
	at = core_timeval(at + 16, p->used.utime, compat);
	at = core_timeval(at, p->used.stime, compat);
	at = core_timeval(at, p->children_usage.utime, compat);
	at = core_timeval(at, p->children_usage.stime, compat);
	n = gregs->get(p, at);
	if (n < 0)
		return 0;
	at += n;
	/* pr_fpvalid, an int that ends the structure. */
	return (size_t)(put_long(at, 1, compat) - pr);
}

/*
 * NT_PRPSINFO: struct elf_prpsinfo. The one of 32 bits has user IDs of 16,
 * and those that do not fit are the overflow ID (Linux SET_UID()).
 */
static size_t core_prpsinfo(uint8_t *ps, const process_t *p, int compat)
{
	const uint32_t uid = from_kuid_munged(p->user_ns, p->uid);
	const uint32_t gid = from_kgid_munged(p->user_ns, p->gid);
	uint8_t *at;
	size_t i;

	memset(ps, 0, PRPSINFO_MAX);
	ps[1] = 'R';
	ps[3] = (uint8_t)p->sched_nice;
	/* After pr_flag, a long. */
	if (compat)
	{
		put16(ps + 8, (uint16_t)(uid > UINT16_MAX ? OVERFLOW_ID : uid));
		put16(ps + 10, (uint16_t)(gid > UINT16_MAX ? OVERFLOW_ID : gid));
		at = ps + 12;
	}
	else
	{
		put32(ps + 16, uid);
		put32(ps + 20, gid);
		at = ps + 24;
	}
	put32(at, (uint32_t)p->tgid);
	put32(at + 4, (uint32_t)p->ppid);
	put32(at + 8, (uint32_t)p->pgid);
	put32(at + 12, (uint32_t)p->sid);
	at += 16;
	memcpy(at, p->comm, PRPSINFO_FNAME - 1);
	at += PRPSINFO_FNAME;
	for (i = 0; p->saved_cmdline && i < p->saved_cmdline_len &&
		    i < PRPSINFO_ARGS - 1; i++)
		at[i] = p->saved_cmdline[i] ? (uint8_t)p->saved_cmdline[i] : ' ';
	while (i > 0 && at[i - 1] == ' ')
		at[--i] = 0;
	return (size_t)(at + PRPSINFO_ARGS - ps);
}

/* NT_FILE: the file-backed mappings and their paths (Linux fill_files_note()). */
static size_t core_files(uint8_t *out, size_t cap, const struct core_vma *v,
			 int nr, int compat)
{
	const size_t word = compat ? sizeof(uint32_t) : sizeof(uint64_t);
	uint64_t count = 0;
	uint8_t *at;
	size_t off;
	int i;

	for (i = 0; i < nr; i++)
		count += v[i].file != NULL;
	off = (2 + count * 3) * word;
	if (off > cap)
		return 0;
	at = put_long(out, count, compat);
	at = put_long(at, CORE_PAGE, compat);
	for (i = 0; i < nr; i++)
	{
		if (!v[i].file)
			continue;
		at = put_long(at, v[i].start, compat);
		at = put_long(at, v[i].end, compat);
		at = put_long(at, v[i].pgoff, compat);
	}
	for (i = 0; i < nr; i++)
	{
		size_t len;

		if (!v[i].file)
			continue;
		len = strlen(file_path(v[i].file)) + 1;
		if (off + len > cap)
			return 0;
		memcpy(out + off, file_path(v[i].file), len);
		off += len;
	}
	return off;
}

/* First page of a file mapping holding an ELF header (MMF_DUMP_ELF_HEADERS). */
static uint64_t core_elf_header_page(address_space_root_t root, uint64_t start)
{
	uint8_t magic[4];

	if (copy_from_user_mm(root, start, magic, sizeof(magic)) != 0)
		return 0;
	return (magic[0] == 0x7f && magic[1] == 'E' && magic[2] == 'L' &&
		magic[3] == 'F') ? CORE_PAGE : 0;
}

/* Linux vma_dump_size() under MMF_DUMP_FILTER_DEFAULT. */
static uint64_t core_dump_size(address_space_root_t root, uint64_t start,
			       uint64_t end, int anon, int shared, int written,
			       uint64_t pgoff)
{
	uint32_t filter = MMF_DUMP_FILTER_DEFAULT;

	if (anon)
		return (filter & (shared ? MMF_DUMP_ANON_SHARED :
				  MMF_DUMP_ANON_PRIVATE)) ? end - start : 0;
	if (shared)
		return (filter & MMF_DUMP_MAPPED_SHARED) ? end - start : 0;
	/* A written private file mapping has anonymous (COW) pages. */
	if (written || (filter & MMF_DUMP_MAPPED_PRIVATE))
		return end - start;
	if ((filter & MMF_DUMP_ELF_HEADERS) && pgoff == 0)
		return core_elf_header_page(root, start);
	return 0;
}

static uint32_t core_prot_flags(int prot)
{
	return ((prot & PROT_READ) ? PF_R : 0) | ((prot & PROT_WRITE) ? PF_W : 0) |
	       ((prot & PROT_EXEC) ? PF_X : 0);
}

static int core_collect(struct core_vma *v, const process_t *p)
{
	const struct mmap_region *r;
	int nr = 0;

	for (r = p->mm->mmap_list; r && nr < CORE_MAX_VMAS; r = r->next)
	{
		int shared = (r->flags & MAP_SHARED) != 0;
		/* Linux: a shared object without a name counts as anonymous. */
		int anon = vma_is_anonymous(r) ||
			   (shared && file_is(r->file, FILE_SHMEM));

		v[nr].start = (uint64_t)(uintptr_t)r->addr;
		v[nr].end = vma_end(r);
		v[nr].flags = core_prot_flags(r->prot);
		v[nr].file = r->file;
		v[nr].pgoff = r->pgoff;
		/* MADV_DONTDUMP: the segment is listed, its contents are not. */
		v[nr].dump = (r->vm_flags & VMA_DONTDUMP) ? 0 :
			     core_dump_size(process_pgd(p), v[nr].start,
					    v[nr].end, anon, shared,
					    (r->prot & PROT_WRITE) ||
					    (r->vm_flags & VMA_WAS_WRITABLE),
					    r->pgoff);
		nr++;
	}
	return nr;
}

/* The registers of @p that are not in its NT_PRSTATUS. @desc: scratch. */
static void core_regset_notes(uint8_t *notes, size_t *off, process_t *p,
			      uint8_t *desc, int compat)
{
	const struct user_regset_view *view = user_regset_view(compat);
	unsigned int i;

	for (i = 1; i < view->n; i++)
	{
		const struct user_regset *rs = &view->regsets[i];
		int len = rs->get(p, desc);

		if (len > 0)
			core_note_of(notes, off, rs->note_name, rs->note_type,
				     desc, (size_t)len);
	}
}

void coredump_task_exit(process_t *p)
{
	struct core_state *core;
	struct core_thread *thread = NULL;
	uint8_t *notes __free(kfree) = NULL;
	uint8_t *desc __free(kfree) = NULL;
	uint64_t flags = process_registry_lock();
	size_t len = 0;
	size_t n;
	int compat;

	/* Its owner waits for this thread to end: it stays. */
	core = p->signal ? p->signal->core_state : NULL;
	process_registry_unlock(flags);
	if (!core || !p->mm)
		return;
	compat = mm_is_compat(p->mm);
	notes = kmalloc(CORE_NOTES_MAX);
	desc = kmalloc(CORE_NOTES_MAX);
	if (!notes || !desc)
		return;
	n = core_prstatus(desc, p, core->sig, compat);
	if (!n)
		return;
	core_note(notes, &len, NT_PRSTATUS, desc, n);
	core_regset_notes(notes, &len, p, desc, compat);
	thread = kmalloc(sizeof(*thread) + len);
	if (!thread)
		return;
	thread->len = len;
	memcpy(thread->notes, notes, len);
	flags = process_registry_lock();
	thread->next = core->threads;
	core->threads = thread;
	process_registry_unlock(flags);
}

static size_t core_build_notes(uint8_t *notes, process_t *p, int sig,
			       const struct core_vma *v, int nr, int compat)
{
	uint8_t *desc __free(kfree) = kmalloc(CORE_NOTES_MAX);
	size_t off = 0;
	size_t n;

	if (!desc)
		return 0;
	/*
	 * The user state the task dies with: the syscall frame holds it on
	 * every path that applies a fatal signal (syscall return, interrupt
	 * return, and a user fault).
	 */
	n = core_prstatus(desc, p, sig, compat);
	if (!n)
		return 0;
	core_note(notes, &off, NT_PRSTATUS, desc, n);
	n = core_prpsinfo(desc, p, compat);
	core_note(notes, &off, NT_PRPSINFO, desc, n);
	n = mm_auxv(p->mm, desc);
	core_note(notes, &off, NT_AUXV, desc, n);
	n = core_files(desc, CORE_NOTES_MAX / 2, v, nr, compat);
	if (n)
		core_note(notes, &off, NT_FILE, desc, n);
	core_regset_notes(notes, &off, p, desc, compat);
	return off;
}

/* Both headers have the same first 24 bytes. The size of this one. */
static size_t core_ehdr(uint8_t *eh, uint16_t phnum, int compat)
{
	const uint16_t size = compat ? ELF32_EHDR_SIZE : ELF64_EHDR_SIZE;
	/* e_ehsize, e_phentsize and e_phnum, before three of sections. */
	uint8_t *at = eh + size - 12;

	memset(eh, 0, ELF64_EHDR_SIZE);
	eh[0] = 0x7f;
	eh[1] = 'E';
	eh[2] = 'L';
	eh[3] = 'F';
	eh[4] = compat ? 1 : 2; /* ELFCLASS32, ELFCLASS64 */
	eh[5] = 1; /* ELFDATA2LSB */
	eh[6] = ELF_EV_CURRENT;
	put16(eh + 16, ET_CORE);
	put16(eh + 18, user_regset_view(compat)->machine);
	put32(eh + 20, ELF_EV_CURRENT);
	/* e_phoff, after e_entry. */
	(void)put_long(eh + (compat ? 28 : 32), size, compat);
	put16(at, size);
	put16(at + 2, compat ? ELF32_PHDR_SIZE : ELF64_PHDR_SIZE);
	put16(at + 4, phnum);
	return size;
}

static size_t core_phdr(uint8_t *ph, uint32_t type, uint32_t flags,
			uint64_t off, uint64_t vaddr, uint64_t filesz,
			uint64_t memsz, uint64_t align, int compat)
{
	uint8_t *at = ph + 4;

	memset(ph, 0, ELF64_PHDR_SIZE);
	put32(ph, type);
	if (!compat)
	{
		put32(at, flags);
		at += 4;
	}
	at = put_long(at, off, compat);
	at = put_long(at, vaddr, compat);
	at = put_long(at, 0, compat); /* p_paddr */
	at = put_long(at, filesz, compat);
	at = put_long(at, memsz, compat);
	if (compat)
	{
		put32(at, flags);
		at += 4;
	}
	return (size_t)(put_long(at, align, compat) - ph);
}

/*
 * An all-zero page reads back the same from a hole; IR0 maps a stack in
 * full at exec, so its untouched pages are zero (Linux dumps the zero page
 * as a hole too).
 */
static int core_page_is_zero(const uint8_t *page)
{
	const uint64_t *w = (const uint64_t *)page;
	size_t i;

	for (i = 0; i < CORE_PAGE / sizeof(*w); i++)
	{
		if (w[i])
			return 0;
	}
	return 1;
}

/* Linux elf_core_dump(): headers, notes, then each mapping's dumped pages. */
static void core_write(struct core_dump *cd, const process_t *p,
		       const struct core_vma *v, int nr,
		       const uint8_t *notes, size_t notes_len,
		       const struct core_state *core, uint8_t *page)
{
	const struct core_thread *thread;
	size_t all_notes = notes_len;
	address_space_root_t root = process_pgd(p);
	const int compat = cd->compat;
	uint64_t note_off = compat ?
		ELF32_EHDR_SIZE + (uint64_t)(nr + 1) * ELF32_PHDR_SIZE :
		ELF64_EHDR_SIZE + (uint64_t)(nr + 1) * ELF64_PHDR_SIZE;
	uint64_t data;
	uint8_t hdr[ELF64_EHDR_SIZE];
	size_t n;
	int i;

	for (thread = core->threads; thread; thread = thread->next)
		all_notes += thread->len;
	data = (note_off + all_notes + CORE_PAGE - 1) & ~(CORE_PAGE - 1);
	n = core_ehdr(hdr, (uint16_t)(nr + 1), compat);
	(void)core_emit(cd, hdr, n);
	n = core_phdr(hdr, PT_NOTE, 0, note_off, 0, all_notes, 0, 4, compat);
	(void)core_emit(cd, hdr, n);
	for (i = 0; i < nr; i++)
	{
		n = core_phdr(hdr, PT_LOAD, v[i].flags, data, v[i].start,
			      v[i].dump, v[i].end - v[i].start, CORE_PAGE,
			      compat);
		(void)core_emit(cd, hdr, n);
		data += v[i].dump;
	}
	/* The dying thread first: a debugger starts there. */
	(void)core_emit(cd, notes, notes_len);
	for (thread = core->threads; thread; thread = thread->next)
		(void)core_emit(cd, thread->notes, thread->len);
	cd->pos = (cd->pos + CORE_PAGE - 1) & ~(CORE_PAGE - 1);
	for (i = 0; i < nr && !cd->truncated; i++)
	{
		uint64_t va;

		for (va = v[i].start; va < v[i].start + v[i].dump; va += CORE_PAGE)
		{
			/* Linux get_dump_page(): a page never touched is a hole. */
			if (is_page_mapped_in_directory(root, va, NULL) != 1 ||
			    copy_from_user_mm(root, va, page, CORE_PAGE) != 0 ||
			    core_page_is_zero(page))
			{
				cd->pos += CORE_PAGE;
				continue;
			}
			if (core_emit(cd, page, CORE_PAGE) != 0)
				break;
		}
	}
	/* A trailing hole still belongs to the file (Linux coredump_write()). */
	if (!cd->truncated)
		(void)vfs_ftruncate(cd->file, (size_t)cd->pos);
}

static struct vfs_file *core_open(const process_t *p, int sig)
{
	const struct ir0_task_cred *cred = ir0_current_cred();
	char name[CORENAME_MAX];
	char *path __free(kfree) = kmalloc(VFS_PATH_MAX);
	if (!path)
		return NULL;
	struct vfs_file *f = NULL;
	mode_t mode = 0600;

	if (core_format_name(name, sizeof(name), p, sig) != 0 ||
	    ir0_resolve_kpath_at(NULL, name, path, VFS_PATH_MAX) != 0)
		return NULL;
	if (cred)
		mode &= (mode_t)~cred->umask;
	/* Linux coredump_file(): replace an old core, create it exclusively. */
	(void)vfs_unlink(path);
	if (vfs_open(path, IR0_O_CREAT | IR0_O_EXCL | IR0_O_WRONLY, mode, &f) != 0)
		return NULL;
	return f;
}

int coredump_wanted(const process_t *p, int sig)
{
	/* Linux elf_format.min_coredump: less than a page dumps nothing. */
	return p->mode == USER_MODE && p->mm && p->dumpable &&
	       sig_kernel_coredump(sig) &&
	       p->rlimits[IR0_RLIMIT_CORE].rlim_cur >= CORE_PAGE;
}

int do_coredump(struct core_state *core)
{
	process_t *p = process_get_current();
	struct core_dump cd;
	struct core_vma *v;
	uint8_t *notes;
	uint8_t *page;
	size_t notes_len;
	int nr;

	memset(&cd, 0, sizeof(cd));
	cd.compat = mm_is_compat(p->mm);
	cd.limit = p->rlimits[IR0_RLIMIT_CORE].rlim_cur;
	v = kmalloc(CORE_MAX_VMAS * sizeof(*v));
	notes = kmalloc(CORE_NOTES_MAX);
	page = kmalloc(CORE_PAGE);
	cd.file = (v && notes && page) ? core_open(p, core->sig) : NULL;
	if (cd.file)
	{
		nr = core_collect(v, p);
		notes_len = core_build_notes(notes, p, core->sig, v, nr,
					     cd.compat);
		core_write(&cd, p, v, nr, notes, notes_len, core, page);
		vfs_close(cd.file);
	}
	while (core->threads)
	{
		struct core_thread *thread = core->threads;

		core->threads = thread->next;
		kfree(thread);
	}
	kfree(v);
	kfree(notes);
	kfree(page);
	/* Linux COREDUMP_STATE_STARTED: the file exists, even if truncated. */
	return cd.file != NULL;
}
