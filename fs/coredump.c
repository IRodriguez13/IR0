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
 */

/* SPDX-License-Identifier: GPL-3.0-only */

#include <ir0/coredump.h>
#include <ir0/process.h>
#include <ir0/signals.h>
#include <ir0/signal_irq.h>
#include <ir0/elf_core.h>
#include <ir0/copy_user.h>
#include <ir0/paging.h>
#include <ir0/kmem.h>
#include <ir0/clock.h>
#include <ir0/cred.h>
#include <ir0/path_user.h>
#include <ir0/mman.h>
#include <ir0/mm_struct.h>
#include <ir0/open_flags.h>
#include <ir0/spinlock.h>
#include <ir0/utimens.h>
#include <ir0/errno.h>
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
#define NT_PRFPREG 2
#define NT_PRPSINFO 3
#define NT_AUXV 6
#define NT_FILE 0x46494c45

#define ELF64_EHDR_SIZE 64
#define ELF64_PHDR_SIZE 56
/* struct elf_prstatus_common and struct elf_prpsinfo on LP64. */
#define PRSTATUS_COMMON_SIZE 112
#define PRPSINFO_SIZE 136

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

/* One mapping of the dying task. @file: -1 anonymous, else the image's. */
struct core_vma
{
	uint64_t start;
	uint64_t end;
	uint64_t dump;
	uint64_t pgoff;
	uint32_t flags;
	int file;
};

struct core_dump
{
	struct vfs_file *file;
	uint64_t pos;
	uint64_t written;
	uint64_t limit;
	int truncated;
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

static void put64(uint8_t *p, uint64_t v)
{
	memcpy(p, &v, sizeof(v));
}

/* Append one "CORE" note to @buf at *@off. */
static void core_note(uint8_t *buf, size_t *off, uint32_t type,
		      const void *desc, size_t len)
{
	uint8_t *n = buf + *off;

	if (*off + 20 + ((len + 3) & ~(size_t)3) > CORE_NOTES_MAX)
		return;
	put32(n, 5);
	put32(n + 4, (uint32_t)len);
	put32(n + 8, type);
	memcpy(n + 12, "CORE\0\0\0", 8);
	memcpy(n + 20, desc, len);
	memset(n + 20 + len, 0, ((len + 3) & ~(size_t)3) - len);
	*off += 20 + ((len + 3) & ~(size_t)3);
}

static void core_timeval(uint8_t *p, uint64_t ticks)
{
	uint64_t us = jiffies_to_usecs(ticks);

	put64(p, us / 1000000ULL);
	put64(p + 8, us % 1000000ULL);
}

/* NT_PRSTATUS: struct elf_prstatus of the dying thread. */
static size_t core_prstatus(uint8_t *pr, const process_t *p, int sig,
			    const struct sigcontext *ctx)
{
	size_t n;

	memset(pr, 0, PRSTATUS_COMMON_SIZE + ELF_CORE_REGS_MAX + 8);
	put32(pr, (uint32_t)sig);
	put16(pr + 12, (uint16_t)sig);
	put64(pr + 16, p->signal_pending);
	put64(pr + 24, p->signal_mask);
	put32(pr + 32, (uint32_t)p->task.pid);
	put32(pr + 36, (uint32_t)p->ppid);
	put32(pr + 40, (uint32_t)p->pgid);
	put32(pr + 44, (uint32_t)p->sid);
	core_timeval(pr + 48, p->utime);
	core_timeval(pr + 64, p->stime);
	core_timeval(pr + 80, p->cutime);
	core_timeval(pr + 96, p->cstime);
	n = elf_core_gregs(ctx, process_tls_get(p), pr + PRSTATUS_COMMON_SIZE);
	put32(pr + PRSTATUS_COMMON_SIZE + n, 1); /* pr_fpvalid */
	return PRSTATUS_COMMON_SIZE + n + 8;
}

/* NT_PRPSINFO: struct elf_prpsinfo. */
static void core_prpsinfo(uint8_t *ps, const process_t *p)
{
	size_t i;

	memset(ps, 0, PRPSINFO_SIZE);
	ps[1] = 'R';
	ps[3] = (uint8_t)p->sched_nice;
	put32(ps + 16, p->uid);
	put32(ps + 20, p->gid);
	put32(ps + 24, (uint32_t)p->tgid);
	put32(ps + 28, (uint32_t)p->ppid);
	put32(ps + 32, (uint32_t)p->pgid);
	put32(ps + 36, (uint32_t)p->sid);
	memcpy(ps + 40, p->comm, 15);
	for (i = 0; p->saved_cmdline && i < p->saved_cmdline_len && i < 79; i++)
		ps[56 + i] = p->saved_cmdline[i] ? (uint8_t)p->saved_cmdline[i] : ' ';
	while (i > 0 && ps[56 + i - 1] == ' ')
		ps[56 + --i] = 0;
}

static size_t core_auxv_len(const struct mm_exec_image *img)
{
	size_t i;

	for (i = 0; i < MM_SAVED_AUXV_PAIRS; i++)
	{
		if (img->saved_auxv[2 * i] == 0)
			return (i + 1) * 16;
	}
	return sizeof(img->saved_auxv);
}

/* NT_FILE: the file-backed mappings and their paths (Linux fill_files_note()). */
static size_t core_files(uint8_t *out, size_t cap, const struct core_vma *v,
			 int nr, const process_t *p)
{
	const char *names[2] = { p->exe_path ? p->exe_path : "",
				 p->mm->image.interp_path };
	uint64_t count = 0;
	size_t off;
	int i;

	for (i = 0; i < nr; i++)
		count += v[i].file >= 0;
	if (16 + count * 24 > cap)
		return 0;
	put64(out, count);
	put64(out + 8, CORE_PAGE);
	off = 16;
	for (i = 0; i < nr; i++)
	{
		if (v[i].file < 0)
			continue;
		put64(out + off, v[i].start);
		put64(out + off + 8, v[i].end);
		put64(out + off + 16, v[i].pgoff);
		off += 24;
	}
	for (i = 0; i < nr; i++)
	{
		size_t len;

		if (v[i].file < 0)
			continue;
		len = strlen(names[v[i].file]) + 1;
		if (off + len > cap)
			return 0;
		memcpy(out + off, names[v[i].file], len);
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

static int core_add(struct core_vma *v, int nr, uint64_t start, uint64_t end,
		    uint32_t flags, int file, uint64_t pgoff, uint64_t dump)
{
	int i;

	if (nr >= CORE_MAX_VMAS || end <= start)
		return nr;
	/* Keep the table sorted by address, as Linux walks the VMAs. */
	for (i = nr; i > 0 && v[i - 1].start > start; i--)
		v[i] = v[i - 1];
	v[i].start = start;
	v[i].end = end;
	v[i].flags = flags;
	v[i].file = file;
	v[i].pgoff = pgoff;
	v[i].dump = dump;
	return nr + 1;
}

static uint32_t core_prot_flags(int prot)
{
	return ((prot & PROT_READ) ? PF_R : 0) | ((prot & PROT_WRITE) ? PF_W : 0) |
	       ((prot & PROT_EXEC) ? PF_X : 0);
}

static int core_collect(struct core_vma *v, const process_t *p)
{
	const mm_struct_t *mm = p->mm;
	address_space_root_t root = process_pgd(p);
	const struct mmap_region *r;
	unsigned int i;
	int nr = 0;

	for (i = 0; i < mm->image.nr_segs; i++)
	{
		const struct mm_image_seg *s = &mm->image.segs[i];

		nr = core_add(v, nr, s->start, s->end, s->flags,
			      (int)s->interp, s->pgoff,
			      core_dump_size(root, s->start, s->end, 0, 0,
					     (s->flags & PF_W) != 0, s->pgoff));
	}
	if (mm->heap_end > mm->heap_start)
		nr = core_add(v, nr, mm->heap_start, mm->heap_end, PF_R | PF_W,
			      -1, 0, mm->heap_end - mm->heap_start);
	for (r = mm->mmap_list; r; r = r->next)
	{
		uint64_t start = (uint64_t)(uintptr_t)r->addr;
		uint64_t end = start + ((r->length + CORE_PAGE - 1) & ~(CORE_PAGE - 1));
		/* Linux: a shared object without a name counts as anonymous. */
		int anon = vma_is_anonymous(r) ||
			   ((r->flags & MAP_SHARED) &&
			    file_is(r->file, FILE_SHMEM));

		/* MADV_DONTDUMP: the segment is listed, its contents are not. */
		nr = core_add(v, nr, start, end, core_prot_flags(r->prot), -1, 0,
			      (r->vm_flags & VMA_DONTDUMP) ? 0 :
			      core_dump_size(root, start, end, anon,
					     (r->flags & MAP_SHARED) != 0,
					     (r->prot & PROT_WRITE) != 0, r->pgoff));
	}
	if (mm->stack_size)
		nr = core_add(v, nr, mm->stack_start,
			      mm->stack_start + mm->stack_size, PF_R | PF_W, -1, 0,
			      mm->stack_size);
	/* Two PT_LOADs of one image may share a page: never dump it twice. */
	for (i = 1; i < (unsigned int)nr; i++)
	{
		if (v[i].start < v[i - 1].end)
		{
			uint64_t cut = v[i - 1].end - v[i].start;

			v[i].start = v[i - 1].end;
			v[i].dump = v[i].dump > cut ? v[i].dump - cut : 0;
			v[i].pgoff += cut / CORE_PAGE;
			if (v[i].end < v[i].start)
				v[i].end = v[i].start;
		}
	}
	return nr;
}

static size_t core_build_notes(uint8_t *notes, const process_t *p, int sig,
			       const struct core_vma *v, int nr)
{
	const struct mm_exec_image *img = &p->mm->image;
	struct sigcontext *ctx;
	uint8_t *desc;
	size_t off = 0;
	size_t n;

	ctx = kmalloc(sizeof(*ctx));
	desc = kmalloc(CORE_NOTES_MAX);
	if (!ctx || !desc)
	{
		kfree(ctx);
		kfree(desc);
		return 0;
	}
	/*
	 * The user state the task dies with: the syscall frame holds it on
	 * every path that applies a fatal signal (syscall return, interrupt
	 * return, and a user fault).
	 */
	signal_fill_sigcontext_from_syscall_frame(ctx, &p->syscall_frame,
						  syscall_frame_return(&p->syscall_frame));
	n = core_prstatus(desc, p, sig, ctx);
	core_note(notes, &off, NT_PRSTATUS, desc, n);
	core_prpsinfo(desc, p);
	core_note(notes, &off, NT_PRPSINFO, desc, PRPSINFO_SIZE);
	core_note(notes, &off, NT_AUXV, img->saved_auxv, core_auxv_len(img));
	n = core_files(desc, CORE_NOTES_MAX / 2, v, nr, p);
	if (n)
		core_note(notes, &off, NT_FILE, desc, n);
	n = elf_core_fpregs(ctx, desc);
	core_note(notes, &off, NT_PRFPREG, desc, n);
	kfree(ctx);
	kfree(desc);
	return off;
}

static void core_ehdr(uint8_t *eh, uint16_t phnum)
{
	memset(eh, 0, ELF64_EHDR_SIZE);
	eh[0] = 0x7f;
	eh[1] = 'E';
	eh[2] = 'L';
	eh[3] = 'F';
	eh[4] = 2; /* ELFCLASS64 */
	eh[5] = 1; /* ELFDATA2LSB */
	eh[6] = ELF_EV_CURRENT;
	put16(eh + 16, ET_CORE);
	put16(eh + 18, elf_core_machine());
	put32(eh + 20, ELF_EV_CURRENT);
	put64(eh + 32, ELF64_EHDR_SIZE);
	put16(eh + 52, ELF64_EHDR_SIZE);
	put16(eh + 54, ELF64_PHDR_SIZE);
	put16(eh + 56, phnum);
}

static void core_phdr(uint8_t *ph, uint32_t type, uint32_t flags, uint64_t off,
		      uint64_t vaddr, uint64_t filesz, uint64_t memsz,
		      uint64_t align)
{
	memset(ph, 0, ELF64_PHDR_SIZE);
	put32(ph, type);
	put32(ph + 4, flags);
	put64(ph + 8, off);
	put64(ph + 16, vaddr);
	put64(ph + 32, filesz);
	put64(ph + 40, memsz);
	put64(ph + 48, align);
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
		       const uint8_t *notes, size_t notes_len, uint8_t *page)
{
	address_space_root_t root = process_pgd(p);
	uint64_t phoff = ELF64_EHDR_SIZE;
	uint64_t note_off = phoff + (uint64_t)(nr + 1) * ELF64_PHDR_SIZE;
	uint64_t data = (note_off + notes_len + CORE_PAGE - 1) & ~(CORE_PAGE - 1);
	uint8_t hdr[ELF64_EHDR_SIZE];
	int i;

	core_ehdr(hdr, (uint16_t)(nr + 1));
	(void)core_emit(cd, hdr, sizeof(hdr));
	core_phdr(hdr, PT_NOTE, 0, note_off, 0, notes_len, 0, 4);
	(void)core_emit(cd, hdr, ELF64_PHDR_SIZE);
	for (i = 0; i < nr; i++)
	{
		core_phdr(hdr, PT_LOAD, v[i].flags, data, v[i].start, v[i].dump,
			  v[i].end - v[i].start, CORE_PAGE);
		(void)core_emit(cd, hdr, ELF64_PHDR_SIZE);
		data += v[i].dump;
	}
	(void)core_emit(cd, notes, notes_len);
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

int do_coredump(int sig)
{
	process_t *p = process_get_current();
	struct core_dump cd;
	struct core_vma *v;
	uint8_t *notes;
	uint8_t *page;
	size_t notes_len;
	int nr;

	if (!p || p->mode != USER_MODE || !p->mm || !p->dumpable ||
	    !sig_kernel_coredump(sig))
		return 0;
	memset(&cd, 0, sizeof(cd));
	cd.limit = p->rlimits[IR0_RLIMIT_CORE].rlim_cur;
	/* Linux elf_format.min_coredump: less than a page dumps nothing. */
	if (cd.limit < CORE_PAGE)
		return 0;

	v = kmalloc(CORE_MAX_VMAS * sizeof(*v));
	notes = kmalloc(CORE_NOTES_MAX);
	page = kmalloc(CORE_PAGE);
	cd.file = (v && notes && page) ? core_open(p, sig) : NULL;
	if (cd.file)
	{
		nr = core_collect(v, p);
		notes_len = core_build_notes(notes, p, sig, v, nr);
		core_write(&cd, p, v, nr, notes, notes_len, page);
		vfs_close(cd.file);
	}
	kfree(v);
	kfree(notes);
	kfree(page);
	/* Linux COREDUMP_STATE_STARTED: the file exists, even if truncated. */
	return cd.file != NULL;
}
