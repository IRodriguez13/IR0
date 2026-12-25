/* SPDX-License-Identifier: GPL-3.0-only */
/*
 * Fixed vDSO load address — must match IR0_ARCH_VDSO_USER_BASE in
 * asm/vdso_contract.h. The ELF header lives at VDSO_BASE (AT_SYSINFO_EHDR)
 * and the [vvar] page just below it (vdso_vvar_base()).
 */
OUTPUT_FORMAT("elf64-littleaarch64", "elf64-littleaarch64", "elf64-littleaarch64")
OUTPUT_ARCH(aarch64)

VDSO_BASE = 0x7FD01000;

PHDRS
{
	text PT_LOAD FLAGS(5) FILEHDR PHDRS; /* PF_R | PF_X */
	dynamic PT_DYNAMIC FLAGS(4); /* PF_R */
	eh_frame_hdr PT_GNU_EH_FRAME FLAGS(4);
}

SECTIONS
{
	. = VDSO_BASE;
	vdso_vvar = . - 4096;
	. = VDSO_BASE + SIZEOF_HEADERS;

	.hash : { *(.hash) } :text
	.gnu.hash : { *(.gnu.hash) }
	.dynsym : { *(.dynsym) }
	.dynstr : { *(.dynstr) }
	.gnu.version : { *(.gnu.version) }
	.gnu.version_d : { *(.gnu.version_d) }
	.gnu.version_r : { *(.gnu.version_r) }
	.dynamic : { *(.dynamic) } :text :dynamic
	.rodata : { *(.rodata*) } :text
	.eh_frame_hdr : { *(.eh_frame_hdr) } :text :eh_frame_hdr
	.eh_frame : { KEEP(*(.eh_frame)) } :text
	.text : { *(.text*) } :text
	/* The linker makes these; the vDSO has no relocations to fill them. */
	.got : { *(.got) }
	.got.plt : { *(.got.plt) }

	/DISCARD/ : {
		*(.comment)
		*(.note.GNU-stack)
		*(.data*)
		*(.bss*)
		*(.plt*)
	}
}

ASSERT(SIZEOF(.got.plt) <= 0x18, "the vDSO must not call through a PLT");
