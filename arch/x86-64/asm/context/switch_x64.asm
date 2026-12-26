; SPDX-License-Identifier: GPL-3.0-only
;
; Raw x86-64 context mechanics behind __switch_to().

global switch_context_x64
global ret_from_fork_asm
extern ret_from_fork
extern _stext
extern _etext
extern switch_report_bad_ret

; Single source: arch/x86-64/include/asm/asm_offsets.h ↔ asm_offsets.inc
%include "arch/x86-64/include/asm/asm_offsets.inc"

section .text

;
; task_t *switch_context_x64(task_t *current, task_t *new,
;                            uint64_t new_kstack_top)
;
; Save all register state into *current, load from *new and continue it.
; A kernel continuation resumes with rax = current ("last", Linux
; switch_to(prev, next, last)). A task whose saved state is a user frame
; has never run (fork child, new image): it continues on new_kstack_top in
; ret_from_fork(current, NULL), which returns to userspace. current=NULL
; skips the save (first transfer); new=NULL returns NULL without switching.
;
; task_t offsets (from kernel/scheduler/task.h):
;   0x00 rax, 0x08 rbx, 0x10 rcx, 0x18 rdx, 0x20 rsi, 0x28 rdi,
;   0x30 r8,  0x38 r9,  0x40 r10, 0x48 r11, 0x50 r12, 0x58 r13,
;   0x60 r14, 0x68 r15, 0x70 rsp, 0x78 rbp, 0x80 rip, 0x88 rflags,
;   0x90 cs,  0x92 ds,  0x94 es,  0x96 fs,  0x98 gs,  0x9A ss,
;   0xB0 cr3
;
switch_context_x64:
    test rsi, rsi
    jz .skip
    test rdi, rdi
    jz .load_only

    ; ---- Save current context (rdi = &current->task) ----

    mov [rdi + 0x00], rax
    mov [rdi + 0x08], rbx
    mov [rdi + 0x10], rcx
    mov [rdi + 0x18], rdx
    mov [rdi + 0x20], rsi
    mov [rdi + 0x28], rdi
    mov [rdi + 0x30], r8
    mov [rdi + 0x38], r9
    mov [rdi + 0x40], r10
    mov [rdi + 0x48], r11
    mov [rdi + 0x50], r12
    mov [rdi + 0x58], r13
    mov [rdi + 0x60], r14
    mov [rdi + 0x68], r15
    mov [rdi + 0x78], rbp

    ; RSP: undo the `call` return-address push to get the caller's RSP
    lea rax, [rsp + 8]
    mov [rdi + 0x70], rax

    ; RIP: return address pushed by `call` — must be in kernel .text
    mov rax, [rsp]
    lea r8, [rel _stext]
    cmp rax, r8
    jb .bad_save_rip
    lea r8, [rel _etext]
    cmp rax, r8
    jae .bad_save_rip
    mov [rdi + TASK_ARCH_RIP_OFFSET], rax
    jmp .save_rflags_ok

.bad_save_rip:
    ; [rsp] was not .text (seen: process_t* → later kernel_ret #UD)
    push rdi
    push rsi
    push rdx
    mov rsi, rdi
    mov rdi, rax
    call switch_report_bad_ret
    pop rdx
    pop rsi
    pop rdi
    mov rax, [rsp]
    mov [rdi + TASK_ARCH_RIP_OFFSET], rax

.save_rflags_ok:
    pushfq
    pop qword [rdi + 0x88]

    mov ax, cs
    mov [rdi + 0x90], ax
    mov ax, ds
    mov [rdi + 0x92], ax
    mov ax, es
    mov [rdi + 0x94], ax
    mov ax, fs
    mov [rdi + 0x96], ax
    mov ax, gs
    mov [rdi + 0x98], ax
    mov ax, ss
    mov [rdi + TASK_ARCH_SS_OFFSET], ax

    mov rax, cr3
    mov [rdi + TASK_ARCH_CR3_OFFSET], rax

.load_only:
    ; ---- Load new context (rsi = &new->task) ----

    mov r11, rsi
    ; r9 keeps current ("last") for the task that resumes; its own r9 is
    ; reloaded from the task slot below.
    mov r9, rdi

    ;
    ; CR3 vs stack ordering (x86-64):
    ; Loading next CR3 while RSP still points at prev's kstack requires every
    ; process mm to map every kstack (shared kernel-half PDPT). When that link
    ; is missing, the next push #PF → #DF (seen in kernel_ret FSBASE scratch
    ; pushes after a user task blocked). For ring-0 resume, switch to next's kstack first while
    ; prev CR3 still maps it, then load next CR3.
    ;
    movzx eax, word [r11 + 0x90]
    test al, 3
    jnz .load_user_cr3

    mov rsp, [r11 + 0x70]
    mov rax, [r11 + TASK_ARCH_CR3_OFFSET]
    mov cr3, rax
    jmp .kernel_ret_resume

    ; First run of a user task: continue on its own kernel stack in
    ; ret_from_fork(last, NULL) (Linux ret_from_fork), which finishes the
    ; switch and returns to userspace through switch_to_user_task().
.load_user_cr3:
    mov rsp, rdx
    and rsp, -16
    mov rax, [r11 + TASK_ARCH_CR3_OFFSET]
    mov cr3, rax
    mov rdi, r9
    xor esi, esi
    call ret_from_fork
    ud2

    ; Ring-0 resume (blocked in kernel syscall path): ret to saved RIP/RSP,
    ; returning "last" in rax.
.kernel_ret_resume:
    mov rax, r9
    mov rbx, [r11 + 0x08]
    mov rcx, [r11 + 0x10]
    mov rdx, [r11 + 0x18]
    mov rsi, [r11 + 0x20]
    mov rdi, [r11 + 0x28]
    mov rbp, [r11 + 0x78]
    mov r8,  [r11 + 0x30]
    mov r9,  [r11 + 0x38]
    mov r10, [r11 + 0x40]
    mov r12, [r11 + 0x50]
    mov r13, [r11 + 0x58]
    mov r14, [r11 + 0x60]
    mov r15, [r11 + 0x68]

    push rax
    push rcx
    push rdx
    mov rax, [r11 + PROC_FS_BASE_OFFSET]
    mov rdx, rax
    shr rdx, 32
    mov ecx, 0xC0000100
    wrmsr
    ; The user GS base waits in IA32_KERNEL_GS_BASE until SWAPGS.
    mov rax, [r11 + TASK_ARCH_USER_GS_BASE_OFFSET]
    mov rdx, rax
    shr rdx, 32
    mov ecx, 0xC0000102
    wrmsr
    pop rdx
    pop rcx
    pop rax

    mov r10, [r11 + TASK_ARCH_RIP_OFFSET]
    lea r8, [rel _stext]
    cmp r10, r8
    jb .bad_ret_rip
    lea r8, [rel _etext]
    cmp r10, r8
    jae .bad_ret_rip
    ; RSP already points at next kstack (see .load_only). Reload from the
    ; task slot before the final jump so a repaired frame stays coherent.
    mov r8, [r11 + 0x48]
    mov rsp, [r11 + 0x70]
    mov r11, r8
    jmp r10

.bad_ret_rip:
    mov rdi, r10
    mov rsi, r11
    call switch_report_bad_ret
    ; fall through unreachable (report panics)

.skip:
    xor eax, eax
    ret

;
; ret_from_fork_asm: first run of a kernel thread (Linux ret_from_fork_asm).
; switch_context_x64() jumps here with "last" in rax and the thread entry in
; rbx (x86_prepare_first_run), on the thread's own stack.
;
ret_from_fork_asm:
    mov rdi, rax
    mov rsi, rbx
    and rsp, -16
    call ret_from_fork
    ud2

;
; switch_to_user_task_asm(const task_t *task)
; Linux ret_from_fork-style entry: load CR3 + GPRs, iretq (no ring-0 MOV SS).
;
global switch_to_user_task_asm
switch_to_user_task_asm:
    test rdi, rdi
    jz .aus_ret

    mov r11, rdi
    mov rax, [r11 + TASK_ARCH_CR3_OFFSET]
    mov cr3, rax

    mov ax, 0x23
    mov ds, ax
    mov es, ax

    ; Restore IA32_FS_BASE from process_t->fs_base. task is at offset 0 of
    ; process_t, so r11 doubles as process_t*. Guarded by _Static_assert in
    ; includes/ir0/process.h.
    mov rax, [r11 + PROC_FS_BASE_OFFSET]
    mov rdx, rax
    shr rdx, 32
    mov ecx, 0xC0000100
    wrmsr
    ; The user GS base waits in IA32_KERNEL_GS_BASE until the SWAPGS below.
    mov rax, [r11 + TASK_ARCH_USER_GS_BASE_OFFSET]
    mov rdx, rax
    shr rdx, 32
    mov ecx, 0xC0000102
    wrmsr

    ; iretq frame: SS, RSP, RFLAGS, CS, RIP. Force IF (0x200) + bit 1 and
    ; clear TF: saved rflags may be IF=0 under cli.
    movzx rax, word [r11 + TASK_ARCH_SS_OFFSET]
    push rax
    push qword [r11 + 0x70]
    mov rax, [r11 + 0x88]
    or rax, 0x202
    and rax, 0xFFFFFFFFFFFFFEFF
    push rax
    movzx rax, word [r11 + 0x90]
    push rax
    push qword [r11 + TASK_ARCH_RIP_OFFSET]

    ; User GPRs from the task; r11 holds the task pointer, so it goes last.
    mov rax, [r11 + 0x00]
    mov rbx, [r11 + 0x08]
    mov rcx, [r11 + 0x10]
    mov rdx, [r11 + 0x18]
    mov rsi, [r11 + 0x20]
    mov rdi, [r11 + 0x28]
    mov r8,  [r11 + 0x30]
    mov r9,  [r11 + 0x38]
    mov r10, [r11 + 0x40]
    mov r12, [r11 + 0x50]
    mov r13, [r11 + 0x58]
    mov r14, [r11 + 0x60]
    mov r15, [r11 + 0x68]
    mov rbp, [r11 + 0x78]
    mov r11, [r11 + 0x48]

    ; To ring 3 (CS at +8): user GS base in. Only RFLAGS changes here, and
    ; iretq reloads it from the frame.
    test byte [rsp + 8], 3
    jz .aus_iret
    swapgs
.aus_iret:
    iretq

.aus_ret:
    ret

section .note.GNU-stack noalloc noexec nowrite progbits
