; SPDX-License-Identifier: GPL-3.0-only
;
; x86-64 interrupt stubs. Each stub pushes its vector number (and a dummy
; error code where the CPU pushes none) and jumps to the common handler.

BITS 64

extern isr_handler64
extern iretq_checkpoint_buf

section .text

; Stub for vectors without a CPU error code
%macro ISR_NOERRCODE 1
global isr%1_64
isr%1_64:
    cli
    push qword 0            ; dummy error code
    push qword %1           ; vector number
    jmp isr_common_stub_64
%endmacro

; Stub for vectors whose error code the CPU already pushed
%macro ISR_ERRCODE 1
global isr%1_64
isr%1_64:
    cli
    push qword %1           ; vector number
    jmp isr_common_stub_64
%endmacro

; CPU exceptions (0-31)
ISR_NOERRCODE 0   ; Divide Error
ISR_NOERRCODE 1   ; Debug Exception
ISR_NOERRCODE 2   ; Non-maskable Interrupt
ISR_NOERRCODE 3   ; Breakpoint
ISR_NOERRCODE 4   ; Overflow
ISR_NOERRCODE 5   ; Bound Range Exceeded
ISR_NOERRCODE 6   ; Invalid Opcode
ISR_NOERRCODE 7   ; Device Not Available
ISR_ERRCODE 8     ; Double Fault
ISR_NOERRCODE 9   ; Coprocessor Segment Overrun
ISR_ERRCODE 10    ; Invalid TSS
ISR_ERRCODE 11    ; Segment Not Present
ISR_ERRCODE 12    ; Stack Segment Fault
ISR_ERRCODE 13    ; General Protection Fault
ISR_ERRCODE 14    ; Page Fault
ISR_NOERRCODE 15  ; Reserved
ISR_NOERRCODE 16  ; x87 FPU Error
ISR_ERRCODE 17    ; Alignment Check
ISR_NOERRCODE 18  ; Machine Check
ISR_NOERRCODE 19  ; SIMD FPU Exception
ISR_NOERRCODE 20  ; Virtualization Exception
ISR_NOERRCODE 21  ; Reserved
ISR_NOERRCODE 22  ; Reserved
ISR_NOERRCODE 23  ; Reserved
ISR_NOERRCODE 24  ; Reserved
ISR_NOERRCODE 25  ; Reserved
ISR_NOERRCODE 26  ; Reserved
ISR_NOERRCODE 27  ; Reserved
ISR_NOERRCODE 28  ; Reserved
ISR_NOERRCODE 29  ; Reserved
ISR_NOERRCODE 30  ; Reserved
ISR_NOERRCODE 31  ; Reserved

; Legacy PIC IRQs (32-47)
ISR_NOERRCODE 32  ; Timer
ISR_NOERRCODE 33  ; Keyboard
ISR_NOERRCODE 34  ; Cascade
ISR_NOERRCODE 35  ; COM2
ISR_NOERRCODE 36  ; COM1
ISR_NOERRCODE 37  ; LPT2
ISR_NOERRCODE 38  ; Floppy
ISR_NOERRCODE 39  ; LPT1
ISR_NOERRCODE 40  ; CMOS
ISR_NOERRCODE 41  ; Free
ISR_NOERRCODE 42  ; Free
ISR_NOERRCODE 43  ; Free
ISR_NOERRCODE 44  ; PS2
ISR_NOERRCODE 45  ; FPU
ISR_NOERRCODE 46  ; ATA1
ISR_NOERRCODE 47  ; ATA2

; Common path for every vector
isr_common_stub_64:
    ; From ring 3 (saved CS at +24: int_no, errcode, RIP, CS): kernel GS
    ; base in, as Linux does on every user->kernel entry.
    test byte [rsp + 24], 3
    jz .from_kernel
    swapgs
.from_kernel:
    ; Save all general-purpose registers
    push rax
    push rcx
    push rdx
    push rbx
    push rbp
    push rsi
    push rdi
    push r8
    push r9
    push r10
    push r11
    push r12
    push r13
    push r14
    push r15

    ; isr_handler64(vector, &frame[int_no, errcode, RIP, CS, RFLAGS, RSP, SS])
    mov rdi, qword [rsp + 120]
    lea rsi, [rsp + 120]
    call isr_handler64

    ; Restore all general-purpose registers
    pop r15
    pop r14
    pop r13
    pop r12
    pop r11
    pop r10
    pop r9
    pop r8
    pop rdi
    pop rsi
    pop rbp
    pop rbx
    pop rdx
    pop rcx
    pop rax

    ; Drop the vector number and error code
    add rsp, 16

    ; Returning to ring 3: normalize SS on iretq frame (sysret uses 0x13).
    ; Frame at rsp: RIP, CS, RFLAGS, RSP, SS (+0, +8, +16, +24, +32).
    test byte [rsp + 8], 3
    jz .kernel_iret

    ; --- FASE 16 PRE: snapshot rax immediately after pop rax, before DS/ES ---
    push rax
    push rcx
    lea rcx, [rel iretq_checkpoint_buf]
    mov qword [rcx + 288], 0x16A1
    mov rax, [rsp + 8]
    mov [rcx + 296], rax
    pop rcx
    pop rax
    ; -------------------------

    mov word [rsp + 32], 0x23
    ; FASE 16 FIX: preserve rax across DS/ES scratch load (otherwise mov ax,0x23
    ; clobbers the low16 of the user-visible rax saved/restored by ISR).
    push rax
    mov ax, 0x23
    mov ds, ax
    mov es, ax
    pop rax

    ; --- FASE 16 POST: snapshot rax immediately before iretq ---
    push rax
    push rcx
    lea rcx, [rel iretq_checkpoint_buf]
    mov qword [rcx + 304], 0x16A2
    mov rax, [rsp + 8]
    mov [rcx + 312], rax
    pop rcx
    pop rax
    ; -------------------------
    swapgs                  ; user GS base back for the return to ring 3
.kernel_iret:

    ; Re-enable interrupts and return
    sti
    iretq
; ===============================================================================
; GNU STACK SECTION - Prevents executable stack warning
; ===============================================================================
section .note.GNU-stack noalloc noexec nowrite progbits