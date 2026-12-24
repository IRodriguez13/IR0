# IR0 — Critical bug casebook

Bugs that cost hours, written down so the next hunt starts from what we
learned. One entry per bug: symptom, why it was hard, root cause, the
technique that found it, what wasted time, and the rule that prevents it.
Add an entry whenever a bug takes more than one session or misleads the
search. Keep entries short; the commit holds the details.

## Debugging playbook (distilled from the entries)

1. **Make it deterministic first.** A crash that reproduces on every boot
   is worth more than any hypothesis. Try 1 CPU early: if it still fails,
   it is not a race and every SMP suspect is gone at once.
2. **KVM is the authority.** A failure seen only on hosted belongs to
   hosted until reproduced on KVM.
3. **Eliminate by measurement, not by reading.** Each detector (read-only
   alias, PTE scan, owner check) should answer one yes/no question. Record
   what each one ruled out.
4. **When the location is known, single-step it.** On 1 CPU, `stepi`
   through the function that ends corrupted while watching the smashed
   word: the first instruction that changes it is the culprit. Faster
   than reasoning, and it does not depend on watchpoints working.
5. **Read the garbage.** Corrupted words are evidence: ASCII text, the
   upper half of a pointer, a neighbour's data. Ask where that exact
   value lives legitimately and how it could arrive here.
6. **Time-box.** Two runs without the deciding datum means change the
   technique, not repeat the run.
7. **Compare with Linux at the trigger, not at the crash.** The crash
   site is often a victim; the divergence from Linux is earlier.

## Entries

### x86 direction flag leaked into the kernel (2026-12-23)

- **Symptom:** the Xfce desktop went black about a minute after start on
  2–4 CPUs (a kernel panic stuck in `smp_send_stop` before printing) and
  panicked on 1 CPU. Xorg's kernel stack held text from another process's
  log message; signal delivery reported "bad frame for signal 0".
- **Why it was hard:** it looked like memory corruption by a foreign
  writer (another CPU, DMA, a stale pointer). Each of those was ruled out
  by a detector, one at a time, over several sessions.
- **Root cause:** `SYSCALL` masked only IF and no interrupt/exception entry
  ran `cld`. A task entering the kernel with DF set (user code inside a
  backward `memmove`) ran kernel C code with DF=1, so every `rep movs/stos`
  copied downward: a struct copy in the log path ran off the start of its
  destination into the caller's return address, and the source ran into
  the previous log record — hence another process's text on the stack.
- **Found by:** reproducing on 1 CPU (proved it was not a race), then
  single-stepping `klog_output` in gdb until its return slot changed: the
  writer was its own `rep movsq`, and the copied values were the previous
  ring entry, which means a backward copy.
- **Wasted time:** chasing hosted-only corruption; foreign-writer detectors
  (direct-map read-only alias, user PTE scans, stack-owner checks, IRQ
  clobber checks); hardware watchpoints that never fired.
- **Prevention:** test `x86_entry_clears_direction_flag`. Rule: every
  kernel entry establishes the C ABI state Linux establishes (DF clear;
  check flags masks and entry stubs against Linux `entry_64.S` and
  `syscall_init()` when touching entry code).

### Hosted acked a TLB shootdown before the guest dropped the page (2026-12-22)

- **Symptom:** `ptrace_wait_smp_stress` read a stale value (`g_stress == 0`)
  on hosted only; page table and frame were correct.
- **Root cause:** hosted emulates the TLB with host mappings applied when
  the guest stub resumes; the shootdown IPI completes while a running
  guest still maps the old page.
- **Found by:** an in-kernel probe printing the PTE and the value at the
  fault (gdb cannot attach to hosted).
- **Wasted time:** about an hour repeating the hosted repro; first
  suspecting the kernel's TLB code.
- **Prevention:** hosted failures are hosted's until reproduced on KVM;
  the case is a listed hosted known failure until hosted quiesces a
  running guest before acking (`hosted-tlb-quiesce` patch, hangs pending).

### A stress test reused a reaped tracee's pid (2026-12-22)

- **Symptom:** `ptrace_wait_smp_stress` failed with status 0 for a pid it
  believed was a tracee.
- **Root cause:** the test, not the kernel: 32k churn children wrapped
  `pid_max`, and a reaped tracee's pid came back as a churn child.
- **Prevention:** a test forgets a pid once it reaps it; stress tests that
  fork many children must tolerate pid reuse, as on Linux.

### Rust kept a stale layout of a C struct (2026-12-24)

- **Symptom:** after a field was added to `struct drm_device`
  (`includes/ir0/drm/drm_drv.h`), x86 conformance hung at a Bluetooth case
  (guest idle in HLT, `stale_no_progress`), every run, far from DRM.
- **Root cause:** the Makefile rebuilt the Rust library only for
  `includes/ir0/*.h`, not subdirectories. bindgen did not rerun, Rust
  allocated the old, smaller `drm_device`, and C wrote the new field past
  its end into the next Rust static.
- **Found by:** bisecting the uncommitted change, then comparing the
  generated `bindings.rs` with the header (the new field was missing).
- **Wasted time:** about an hour of conformance runs and two wrong
  suspects (host load, the master logic).
- **Prevention:** `RUST_C_HEADERS` depends on every header under
  `includes/` and `arch/$(ARCH)/include/`. When a struct Rust allocates
  changes, check `bindings.rs` before chasing the symptom.

### execve entered the new image at a kernel address (2026-12-24)

- **Symptom:** under SMP=4, right after execve the first instruction fault
  was at RIP 0x144754 (a supervisor page), SIGSEGV; proc_exec_*,
  ptrace_exec_sigtrap, smp_exec_from_every_thread, rarely on dev, in 5 of 8
  runs once page faults ran under a read mmap_lock.
- **Root cause:** on x86 task->arch.rip/rsp are the user return state and
  also the kernel context switch_context_x64() saves. execve set the entry
  before elf_setup_stack(), and exec_enter() read ip/sp from the task after
  fput()/kfree(): a sleep in between made them the context_switch() resume
  address and a kernel stack. More sleeping points made it frequent.
- **Found by:** a trace showing find_vma(0x144754) NULL with the first VMA
  at 0x400000, then addr2line on kernel-x64.bin: the RIP was
  context_switch() right after switch_to.
- **Wasted time:** about two hours suspecting the VMA tree and the new
  fault locking.
- **Prevention:** execve keeps the entry and stack in p->syscall_frame,
  which no switch touches, and always enters from it. Never keep user
  return state in task->arch across code that may sleep. A user RIP inside
  kernel text means "switched-out context used as user state".
