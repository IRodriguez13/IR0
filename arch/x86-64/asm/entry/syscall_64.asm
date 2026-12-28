; SPDX-License-Identifier: GPL-3.0-only
; Linux x86-64 syscall instruction entry (MSR LSTAR)
;
; ABI contract (Linux x86-64 syscall):
;   IN : rax = syscall_nr
;        rdi, rsi, rdx, r10, r8, r9 = args 0..5
;        rcx = user RIP   (set by syscall insn)
;        r11 = user RFLAGS (set by syscall insn)
;   OUT: rax = return value
;        rcx, r11 = clobbered (sysret restores RIP/RFLAGS from them)
;        ALL OTHER GPR (rbx, rbp, rdi, rsi, rdx, r10, r8, r9, r12-r15)
;        must be preserved across the syscall.
;
; Stack discipline:
;   The syscall instruction does NOT switch RSP automatically (unlike int 0x80,
;   which uses TSS.RSP0). As in Linux, SWAPGS brings this CPU's area and the
;   running task's kernel stack top comes from it (set on every context
;   switch). Its scratch word is only used for the instructions before the
;   user RSP is pushed (IF is masked by SFMASK); the exit path restores the
;   user RSP from that pushed slot, so a task that slept inside the syscall
;   returns with its own value (Linux pt_regs->sp), on whatever CPU.
;
; Interrupts (Linux PREEMPT_NONE): IF stays masked until the user frame is
; saved, then the syscall body runs with
; IRQs on. They are masked again as soon as syscall_dispatch() returns, so
; the user register restore and sysret never take an interrupt.
;
; Violating ABI corrupts user computation across any syscall whose caller keeps
; a live value in those registers (e.g. a libc that keeps the TLS pointer in
; %rdx across `syscall gettid`).
[BITS 64]

global syscall_insn_entry_asm
global syscall32_ignore_asm
extern syscall_dispatch
extern process_capture_syscall_frame_at_entry
extern process_syscall_restore_exit_regs

; struct ir0_cpu_local (includes/ir0/percpu.h)
%define CPU_KERNEL_STACK  8
%define CPU_ENTRY_SCRATCH 16

section .text

syscall_insn_entry_asm:
    ; Kernel GS base (this CPU's struct ir0_cpu_local) in, user GS base out;
    ; the exit swaps back right before sysret (Linux entry_SYSCALL_64).
    swapgs
    mov [gs:CPU_ENTRY_SCRATCH], rsp
    mov rsp, [gs:CPU_KERNEL_STACK]

    ; ---- Stage 1: snapshot callee-saved + RIP/RFLAGS first ----
    ;
    ; Layout consumed by process_capture_syscall_frame_at_entry (frame_base ptr):
    ;   [+0]=rbx [+8]=rbp [+16]=r12 [+24]=r13 [+32]=r14 [+40]=r15
    ;   [+48]=rflags [+56]=rip [+64]=user_rsp
    push qword [gs:CPU_ENTRY_SCRATCH] ; user RSP (consumed by process_capture)
    push rcx           ; user RIP
    push r11           ; user RFLAGS
    push r15
    push r14
    push r13
    push r12
    push rbp
    push rbx

    ; ---- Stage 2: PRESERVE Linux-ABI args BEFORE any C call ----
    ;
    ; A System V C call (process_capture / syscall_dispatch) is free to clobber
    ; rdi, rsi, rdx, rcx, r8, r9, r10, r11. We must save them BEFORE such a
    ; call so we can restore them at sysret per the Linux syscall ABI.
    push rdi           ; user arg0
    push rsi           ; user arg1
    push rdx           ; user arg2
    push r10           ; user arg3
    push r8            ; user arg4
    push r9            ; user arg5
    push rax           ; syscall nr (also volatile across C call)

    ; Stack layout from current rsp:
    ;   [+0]=rax(nr)
    ;   [+8]=r9   [+16]=r8   [+24]=r10  [+32]=rdx  [+40]=rsi  [+48]=rdi
    ;   [+56]=rbx [+64]=rbp  [+72]=r12  [+80]=r13  [+88]=r14  [+96]=r15
    ;   [+104]=rflags [+112]=rip [+120]=user_rsp

    ; ---- Stage 3: capture user frame (rdi = &rbx in stack) ----
    lea rdi, [rsp + 56]
    call process_capture_syscall_frame_at_entry

    ; ---- Stage 4: the entry state is saved, the body takes interrupts ----
    ;
    ; DS and ES stay the program's: 64-bit code does not use them.
    sti

    ; ---- Stage 5: marshal args from saved stack to System V ABI ----
    ;
    ; syscall_dispatch(uint64_t nr, a1, a2, a3, a4, a5, a6) — System V uses
    ; rdi, rsi, rdx, rcx, r8, r9 for args 1-6, and stack for arg 7+.
    pop rax            ; rax = syscall_nr
    ; After pop, stack [+0]=r9 [+8]=r8 [+16]=r10 [+24]=rdx [+32]=rsi [+40]=rdi
    mov rdi, rax       ; arg1 = nr
    mov rsi, [rsp + 40]   ; arg2 = user rdi
    mov rdx, [rsp + 32]   ; arg3 = user rsi
    mov rcx, [rsp + 24]   ; arg4 = user rdx
    mov r8,  [rsp + 16]   ; arg5 = user r10
    mov r9,  [rsp + 8]    ; arg6 = user r8
    push qword [rsp + 0]  ; arg7 (stack) = user r9
    call syscall_dispatch
    cli                   ; exit path: no interrupt until sysret
    add rsp, 8            ; drop stack arg slot
    ; rax = retval; C call clobbered volatile regs (we'll restore from stack).

    ; ---- Stage 5b: return through the task's syscall frame ----
    ;
    ; The frame captured at entry is this task's pt_regs: a restart or a
    ; signal handler set up on the way out lives there. Write it back over
    ; the saved slots (r9 .. user RSP) before they are popped.
    push rax
    lea rdi, [rsp + 8]
    call process_syscall_restore_exit_regs
    pop rax

    ; ---- Stage 6: restore user GPR per Linux syscall ABI ----
    pop r9
    pop r8
    pop r10
    pop rdx
    pop rsi
    pop rdi

    pop rbx
    pop rbp
    pop r12
    pop r13
    pop r14
    pop r15
    pop r11               ; user RFLAGS (sysret loads into RFLAGS)
    pop rcx               ; user RIP    (sysret loads into RIP)
    ; [rsp] = user RSP pushed in Stage 1; reloaded right before sysret.

    mov rsp, [rsp]              ; user RSP from this task's own frame

    ; Force IF in R11. Shared syscall stack / cli save can leave IF=0 and
    ; sysret would return to user mode with IRQs masked (no keyboard IRQ).
    or r11, 0x200

    swapgs                      ; user GS base back; IF is still masked
    o64 sysret

;
; SYSCALL from 32-bit code, which AMD CPUs take to IA32_CSTAR (Linux
; entry_SYSCALL32_ignore): no 32-bit system call yet. Nothing here touches
; memory: RSP and GS are the program's.
;
syscall32_ignore_asm:
    mov eax, -38       ; -ENOSYS
    sysret             ; to 32-bit code: no REX.W

section .note.GNU-stack noalloc noexec nowrite progbits
