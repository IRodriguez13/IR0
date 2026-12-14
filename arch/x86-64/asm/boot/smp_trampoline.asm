; SPDX-License-Identifier: GPL-3.0-only
;
; AP start-up trampoline (Linux arch/x86/realmode/rm/trampoline_64.S).
; smpboot.c copies [smp_trampoline_start, smp_trampoline_end) to the
; page at SMP_TRAMPOLINE_BASE below 1 MiB, fills the parameter block and
; sends INIT, SIPI, SIPI with that page number. The AP starts here in real
; mode at CS:IP = (BASE >> 4):0, enters protected mode, then long mode on
; the kernel page tables, and calls the C entry on its idle task's stack.

SMP_TRAMPOLINE_BASE equ 0x8000

%define TADDR(label) (SMP_TRAMPOLINE_BASE + (label) - smp_trampoline_start)

section .rodata
align 16

global smp_trampoline_start
global smp_trampoline_end
global smp_trampoline_params

[BITS 16]
smp_trampoline_start:
    cli
    cld
    xor ax, ax
    mov ds, ax
    mov es, ax
    mov ss, ax
    lgdt [TADDR(tramp_gdtr)]
    mov eax, cr0
    or eax, 1                       ; CR0.PE
    mov cr0, eax
    jmp dword 0x08:TADDR(tramp_pm32)

[BITS 32]
tramp_pm32:
    mov ax, 0x10
    mov ds, ax
    mov es, ax
    mov ss, ax

    mov eax, cr4
    or eax, 1 << 5                  ; CR4.PAE
    mov cr4, eax

    mov eax, [TADDR(tramp_cr3)]
    mov cr3, eax

    mov ecx, 0xC0000080             ; IA32_EFER
    rdmsr
    or eax, (1 << 8) | (1 << 11)    ; LME + NXE, as the boot CPU
    wrmsr

    mov eax, cr0
    or eax, (1 << 31) | (1 << 16)   ; PG + WP
    mov cr0, eax

    jmp 0x18:TADDR(tramp_lm64)

[BITS 64]
tramp_lm64:
    mov ax, 0x20
    mov ds, ax
    mov es, ax
    mov ss, ax
    mov rsp, [TADDR(tramp_stack)]
    mov edi, [TADDR(tramp_cpu)]
    mov rax, [TADDR(tramp_entry)]
    call rax
.dead:
    cli
    hlt
    jmp .dead

align 16
tramp_gdt:
    dq 0x0000000000000000           ; null
    dq 0x00CF9A000000FFFF           ; 0x08: 32-bit code
    dq 0x00CF92000000FFFF           ; 0x10: 32-bit data
    dq 0x00AF9A000000FFFF           ; 0x18: 64-bit code
    dq 0x00AF92000000FFFF           ; 0x20: 64-bit data
tramp_gdt_end:

tramp_gdtr:
    dw tramp_gdt_end - tramp_gdt - 1
    dd TADDR(tramp_gdt)

; Parameter block, written by smpboot.c in the low copy (struct
; x86_trampoline_params): page-table root, stack top, C entry, CPU id.
align 8
smp_trampoline_params:
tramp_cr3:      dq 0
tramp_stack:    dq 0
tramp_entry:    dq 0
tramp_cpu:      dd 0
                dd 0
smp_trampoline_end:

section .note.GNU-stack noalloc noexec nowrite progbits
