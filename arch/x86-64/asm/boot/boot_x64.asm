; SPDX-License-Identifier: GPL-3.0-only
; x86-64 early boot mechanics; layout policy is selected by the build.
;/**
; * IR0 Kernel — Core system software
; * Copyright (C) 2025  Iván Rodriguez
; *
; * This file is part of the IR0 Operating System.
; * Distributed under the terms of the GNU General Public License v3.0.
; * See the LICENSE file in the project root for full license information.
; *
; * File: boot_x64.asm
; * Description: x86-64 boot loader with long mode setup, paging, and kernel entry
; */

; The image is linked at KERNEL_MAP plus its load address (linker.ld). Until
; paging is on, and in what the CPU or a page table reads as a physical
; address, a symbol is used minus KERNEL_MAP (Linux head_64.S, __pa()).
KERNEL_MAP equ 0xFFFFFFFF80000000
%define PA(symbol) ((symbol) - KERNEL_MAP)

BOOT_STACK_SIZE equ 65536

; Multiboot header
; flags bit 2 = request graphics mode (mode_type, width, height, depth), at
; offset 32: the five address fields before it are there even without the
; flag that makes them valid (Multiboot 0.6.96, 3.1.1). GRUB makes the mode
; its gfxpayload when it loads the kernel, over what grub.cfg set before.

section .multiboot
align 4
    dd 0x1BADB002               ; Magic
    dd 0x04                     ; Flags: bit 2 = graphics mode
    dd -(0x1BADB002 + 0x04)      ; Checksum
    times 5 dd 0                 ; header_addr .. entry_addr: the ELF headers tell
    dd 0                         ; mode_type: 0 = linear graphics
    dd 1280                      ; width (pixels)
    dd 800                       ; height (pixels)
    dd 32                        ; depth (bpp)


; Stack

section .bss
align 16
; kmain() runs on it until the boot CPU's first task switch.
stack_bottom:
    resb BOOT_STACK_SIZE
stack_top:

section .text

[BITS 32]

global _start
extern kmain

; Main text segment
_start:
    ; Multiboot check
    cmp eax, 0x2BADB002
    jne .no_multiboot

    ; Initial Stack 
    mov esp, PA(stack_top)

    ; PAE on

    mov eax, cr4
    or eax, 1 << 5              ; CR4.PAE
    mov cr4, eax

    ; Long Mode (LME)

    ; IA32_EFER: LME (bit 8) for long mode; NXE (bit 11) before paging so PTE bit 63 is NX
    mov ecx, 0xC0000080         ; IA32_EFER MSR
    rdmsr
    or eax, (1 << 8) | (1 << 11) ; LME + NXE
    wrmsr

    ; Config CR3

    mov eax, PA(pml4_minimal)
    mov cr3, eax

    ; Paging on: CR0.PG (bit 31) and CR0.WP (bit 16) together

    mov eax, cr0
    or eax, (1 << 31) | (1 << 16) ; PG + WP
    mov cr0, eax

    ; GDT load before to replace it in c code.

    lgdt [PA(gdt_descriptor)]

    ; Salto far a 64-bit
    jmp CODE_SEL:PA(modo_64bit)

.no_multiboot: ; panic if multiboot crashes
    mov dword [0xB8000], 0x4F4E4F4D  ; "MN"
    cli
    hlt

; 64-bit code
[BITS 64]
modo_64bit:
    ; Still on the identity map: go on at the linked address
    mov rax, modo_64bit_high
    jmp rax

modo_64bit_high:
    ; Segments
    mov ax, DATA_SEL
    mov ds, ax
    mov es, ax
    mov ss, ax
    xor ax, ax
    mov fs, ax
    mov gs, ax

    mov rsp, stack_top

    ; Pass multiboot info (ebx) to kmain as first arg (rdi)
    mov edi, ebx

    ; jump to kernel
    call kmain

.halt: ; primitive panic if returns
    cli
    hlt
    jmp .halt

; Boot page tables, supervisor only: the first 512 MiB of physical memory
; at 0 (dropped by x86_boot_identity_drop()) and at KERNEL_MAP, where the
; image runs (trimmed to the image by the same function).
; 0x3 = Present + RW, 0x83 = Present + RW + PS (2 MiB page)
section .data
align 4096
pml4_minimal:
    dq PA(pdp_minimal) + 0x3
    times 510 dq 0
    dq PA(pdp_image) + 0x3

align 4096
pdp_minimal:
    dq PA(pd_minimal) + 0x3
    times 511 dq 0

align 4096
pdp_image:
    times 510 dq 0
    dq PA(pd_image) + 0x3
    dq 0

%macro PD_FIRST_512M 0
%assign i 0
%rep 256
    dq i * 0x200000 + 0x83
%assign i i+1
%endrep
    times 256 dq 0
%endmacro

align 4096
pd_minimal:
    PD_FIRST_512M

align 4096
pd_image:
    PD_FIRST_512M


align 16

gdt_start:
    dq 0x0000000000000000        ; Null
    dq 0x00AF9A000000FFFF        ; Code 64-bit (base=0, limit=FFFFF, gran=4K)
    dq 0x00AF92000000FFFF        ; Data 64-bit (base=0, limit=FFFFF, gran=4K)
gdt_end:

gdt_descriptor:
    dw gdt_end - gdt_start - 1
    dq PA(gdt_start)               ; until gdt_install() loads the C table

; Selectors
CODE_SEL equ 0x08
DATA_SEL equ 0x10
; ===============================================================================
; GNU STACK SECTION - Prevents executable stack warning
; ===============================================================================
section .note.GNU-stack noalloc noexec nowrite progbits
