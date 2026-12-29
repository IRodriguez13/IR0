; SPDX-License-Identifier: GPL-3.0-only
;
; x86-64 interrupt stubs. Each stub pushes its vector number (and a dummy
; error code where the CPU pushes none) and jumps to the common handler.

BITS 64

extern isr_handler64
extern debug_trap_kernel

; struct ir0_cpu_local (includes/ir0/percpu.h)
%define CPU_KERNEL_STACK  8
%define CPU_ENTRY_SCRATCH 16
%define MSR_GS_BASE 0xC0000101
; Above the frame of #DB on its stack (tss.c): the kernel's GS base here.
%define DB_STACK_GS_BASE 40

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
; Local APIC vectors (asm/irq_vectors.h): AP timer, spurious
ISR_NOERRCODE 48 ; MSI
ISR_NOERRCODE 49 ; MSI
ISR_NOERRCODE 50 ; MSI
ISR_NOERRCODE 51 ; MSI
ISR_NOERRCODE 52 ; MSI
ISR_NOERRCODE 53 ; MSI
ISR_NOERRCODE 54 ; MSI
ISR_NOERRCODE 55 ; MSI
ISR_NOERRCODE 56 ; MSI
ISR_NOERRCODE 57 ; MSI
ISR_NOERRCODE 58 ; MSI
ISR_NOERRCODE 59 ; MSI
ISR_NOERRCODE 60 ; MSI
ISR_NOERRCODE 61 ; MSI
ISR_NOERRCODE 62 ; MSI
ISR_NOERRCODE 63 ; MSI
ISR_NOERRCODE 64 ; MSI
ISR_NOERRCODE 65 ; MSI
ISR_NOERRCODE 66 ; MSI
ISR_NOERRCODE 67 ; MSI
ISR_NOERRCODE 68 ; MSI
ISR_NOERRCODE 69 ; MSI
ISR_NOERRCODE 70 ; MSI
ISR_NOERRCODE 71 ; MSI
ISR_NOERRCODE 72 ; MSI
ISR_NOERRCODE 73 ; MSI
ISR_NOERRCODE 74 ; MSI
ISR_NOERRCODE 75 ; MSI
ISR_NOERRCODE 76 ; MSI
ISR_NOERRCODE 77 ; MSI
ISR_NOERRCODE 78 ; MSI
ISR_NOERRCODE 79 ; MSI
ISR_NOERRCODE 128 ; IA32_SYSCALL_VECTOR
ISR_NOERRCODE 236 ; LOCAL_TIMER_VECTOR
ISR_NOERRCODE 252 ; CALL_FUNCTION_VECTOR
ISR_NOERRCODE 253 ; RESCHEDULE_VECTOR
ISR_NOERRCODE 255 ; SPURIOUS_APIC_VECTOR

;
; Debug Exception, on a stack of its own. After a MOV SS of ring 3 it is put
; off for one instruction: when that one enters the kernel, #DB finds the
; first instruction of an entry, the user's GS base in and, after SYSCALL,
; the user's RSP too (CVE-2018-8897).
;
global isr1_64
isr1_64:
    cld
    test byte [rsp + 8], 3  ; CS
    jz .kernel

    ; From ring 3: on the task's stack as any other (Linux does the same).
    ; The handler may sleep, and #DB may come again.
    swapgs
    mov [gs:CPU_ENTRY_SCRATCH], rax
    mov rax, rsp
    mov rsp, [gs:CPU_KERNEL_STACK]
    push qword [rax + 32]   ; SS
    push qword [rax + 24]   ; RSP
    push qword [rax + 16]   ; RFLAGS
    push qword [rax + 8]    ; CS
    push qword [rax]        ; RIP
    push qword 0
    push qword 1
    mov rax, [gs:CPU_ENTRY_SCRATCH]
    jmp isr_common_stub_64.entered

    ; From ring 0, at any instruction: the GS base may be either one, so it
    ; is written, and written back.
.kernel:
    push qword 0
    push qword 1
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
    mov ecx, MSR_GS_BASE
    rdmsr
    mov ebx, eax
    mov r12d, edx
    mov eax, [rsp + 14 * 8 + DB_STACK_GS_BASE]
    mov edx, [rsp + 14 * 8 + DB_STACK_GS_BASE + 4]
    wrmsr
    lea rdi, [rsp + 12 * 8]
    mov rbp, rsp
    and rsp, -16
    call debug_trap_kernel
    mov rsp, rbp
    mov ecx, MSR_GS_BASE
    mov eax, ebx
    mov edx, r12d
    wrmsr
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
    add rsp, 16
    iretq

; Common path for every vector
isr_common_stub_64:
    ; The interrupted code may run with DF set; C code assumes it clear
    ; (Linux clears it on every entry).
    cld
    ; From ring 3 (saved CS at +24: int_no, errcode, RIP, CS): kernel GS
    ; base in, as Linux does on every user->kernel entry.
    test byte [rsp + 24], 3
    jz .from_kernel
.from_user:
    swapgs
.entered:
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

    ; Frame at rsp: RIP, CS, RFLAGS, RSP, SS (+0, +8, +16, +24, +32). CS and
    ; SS go back as they came: 32-bit code returns to 32-bit code. DS, ES, FS
    ; and GS were never touched.
    test byte [rsp + 8], 3
    jnz return_to_user_iret
    iretq

    ; Ring 0, unless the one instruction that may fault on what a program
    ; chose did: IRETQ to a CS or SS that a signal frame, a tracer or
    ; modify_ldt(2) left invalid, or to a non-canonical RIP. It has loaded
    ; nothing, and the registers are the program's, GS base included. Make
    ; the frame the one of a fault in ring 3 on the state it was to load
    ; (Linux fixup_bad_iret()): the program gets the signal.
.from_kernel:
    push rax
    lea rax, [rel user_iretq]
    cmp [rsp + 24], rax     ; RIP
    pop rax
    jne .entered
    push rax
    push rcx
    mov rcx, [rsp + 56]     ; the RSP of the fault: IRETQ's frame
    mov rax, [rcx]
    mov [rsp + 32], rax     ; RIP
    mov rax, [rcx + 8]
    mov [rsp + 40], rax     ; CS
    mov rax, [rcx + 16]
    mov [rsp + 48], rax     ; RFLAGS
    mov rax, [rcx + 24]
    mov [rsp + 56], rax     ; RSP
    mov rax, [rcx + 32]
    mov [rsp + 64], rax     ; SS
    pop rcx
    pop rax
    jmp .from_user

;
; The one way to ring 3 by IRETQ: jumped to with the user registers loaded,
; interrupts masked and the frame (RIP, CS, RFLAGS, RSP, SS) at rsp.
;
global return_to_user_iret
return_to_user_iret:
    swapgs                  ; user GS base in
user_iretq:
    iretq
; ===============================================================================
; GNU STACK SECTION - Prevents executable stack warning
; ===============================================================================
section .note.GNU-stack noalloc noexec nowrite progbits

; Entry points of the MSI vectors, in vector order (X86_FIRST_MSI_VECTOR).
section .rodata
global isr_msi_table
isr_msi_table:
    dq isr48_64
    dq isr49_64
    dq isr50_64
    dq isr51_64
    dq isr52_64
    dq isr53_64
    dq isr54_64
    dq isr55_64
    dq isr56_64
    dq isr57_64
    dq isr58_64
    dq isr59_64
    dq isr60_64
    dq isr61_64
    dq isr62_64
    dq isr63_64
    dq isr64_64
    dq isr65_64
    dq isr66_64
    dq isr67_64
    dq isr68_64
    dq isr69_64
    dq isr70_64
    dq isr71_64
    dq isr72_64
    dq isr73_64
    dq isr74_64
    dq isr75_64
    dq isr76_64
    dq isr77_64
    dq isr78_64
    dq isr79_64
