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

### Loopback processed inside the send corrupted an mm (2026-12-24)

- **Symptom:** with the inet sockets in Rust, x86 conformance (SMP=4)
  stopped after smp_sockets_come_and_go in 3 of 3 runs: a stall with CPU0
  in rwsem_wait <- mapping_wrprotect_range <- fb_defio_flush, and once a
  general protection fault in mm_wrprotect_mapping walking the VMA list of
  another task (comm=fb_defio). The base tree passed.
- **Root cause (partly open):** ipv4::send ran the backlog (net_core::drain)
  nested in the sending syscall whenever the device was lo, so a storm of
  UDP sends to 127.0.0.1 processed every queued frame (UDP delivery, ICMP
  port unreachable, TCP input and output) on a 32 KiB kmalloc'd kernel
  stack without a guard page. The Rust frames on that path are 3-4 KiB
  each; an overflow into a neighbouring heap block (a VMA) fits the
  corruption, but it was not proven.
- **Found by:** a temporary trylock loop in mapping_wrprotect_range turned
  the stall into the GP fault; addr2line on kernel-x64.bin; the base tree
  green on the same conformance.
- **Fix:** nothing processes the backlog inside a send. What goes to lo waits
  for the net_rx thread, or for the next receive, poll or connect wait,
  which drain it first (Linux runs it as a softirq on its own stack). Green
  2 of 2 runs afterwards.
- **Prevention:** never run receive processing nested in a transmit. A
  corrupted VMA list or mm rwsem right after a socket storm means "look at
  stack depth and heap overwrites in the net path" before the mm code.
  Kernel stacks still have no guard page: that is the open half.

### bash stopped itself at login: getpgrp(2) was not decoded on x86 (2026-12-24)

- **Symptom:** Debian's getty took the password and the console hung; the
  kernel was idle, bash sat in state T.
- **Root cause:** x86 syscall 111 (getpgrp) had no number in IR0's decoder
  although the identity was implemented. glibc calls it through an
  unchecked INTERNAL_SYSCALL, so bash read -ENOSYS (-38) as its process
  group, compared it with TIOCGPGRP's 602, decided it was in the
  background and sent itself SIGTTIN.
- **Found by:** gdb (all CPUs idle), a /proc monitor in inittab (State T),
  then the host's strace copied into the image: TIOCGPGRP=602 followed by
  kill(0, SIGTTIN).
- **Fix:** one decoder for every ISA generated from <ir0/syscall_id.h>
  and uapi-check refusing an implemented identity the ISA's Linux table
  numbers but IR0 does not export.
- **Prevention:** a hang right after a login or an exec with the task in
  state T is job control: strace the shell before suspecting the tty.
  A libc wrapper that does not check errors turns ENOSYS into data.

### Debian's concurrent boot spun in startpar: a temporary signal mask was undone too early (2026-12-24)

- **Symptom:** sysvinit's makefile-style boot stopped after the first
  scripts; their parents were zombies and startpar used a whole CPU.
- **Root cause:** pselect6, ppoll and epoll_pwait put the caller's mask
  back before returning EINTR. startpar blocks SIGCHLD and waits in
  pselect6 with it unblocked: the signal interrupted the call, but at the
  return to user mode SIGCHLD was blocked again, its handler never ran,
  and every following pselect6 returned EINTR at once.
- **Found by:** a startpar wrapper that dumped /proc/*/stat and status at
  40 s (zombies, SigBlk with SIGCHLD), then strace attached to the
  spinning pid (pselect6 ... = EINTR in a loop).
- **Fix:** Linux restore_saved_sigmask_unless(): an interrupted call keeps
  the temporary mask for the handler and the syscall exit restores the
  caller's, the mechanism rt_sigsuspend already used.
- **Prevention:** any syscall that takes a temporary mask must leave it
  installed for the signal it let through.

### A netlink reader waited forever for the ack it already had (2026-12-24)

- **Symptom:** a conformance case reading a genetlink answer, then its
  NLM_F_ACK, stalled the guest.
- **Root cause:** the shared netlink writer packed the answer and the ack
  into one datagram; Linux sends the ack as its own skb (netlink_ack()),
  so the second recvmsg had nothing to read.
- **Fix:** every answer and every ack is flushed as a datagram of its own.
- **Prevention:** compare datagram boundaries, not only bytes, with Linux
  when a protocol is message based.

### A datagram over lo missed the sender's next receive under SMP (2026-12-25)

- **Symptom:** sock_udp_send_uses_peer failed once in a full run (recvfrom
  with MSG_DONTWAIT right after sendto over lo returned EAGAIN); a new raw
  IP_HDRINCL case failed the same way every time.
- **Root cause:** the receive backlog had a drainer flag: a task that found
  another CPU draining returned at once, before that drainer had delivered
  the frame the task itself had just queued to lo.
- **Found by:** reordering two receives in the failing case made it pass,
  which pointed at who drains; a stress case (3000 send+recv pairs against
  another CPU's lo traffic) then failed 3 of 3 runs.
- **Fix:** the drain is a sleeping mutex: a second drainer waits for the
  first and takes what is left, so a send's lo frames are delivered when
  the sender's poll returns, as Linux does in the softirq that ends the send.
- **Prevention:** a "someone else is doing it" shortcut must still wait for
  the work the caller depends on.

### A Rust probe overflowed the arm64 boot stack into the IRQ backend (2026-12-25)

- **Symptom:** arm64 panicked at 0.03 s, a page fault at address 9 in
  arm64_irq_backend_enable(); x86 booted the same driver fine.
- **Root cause:** the virtio-net probe moved its rings (arrays of buffers,
  kilobytes) by value through several functions; the 16 KiB boot stack
  overflowed downwards into the .bss variable just below it, the IRQ
  backend's ops pointer, which then read as 1.
- **Found by:** the faulting load was `ops->enable` with ops == 1; `nm -n`
  showed g_ops right under boot_stack.
- **Fix:** build large driver state in place in its static, never as a
  stack temporary.
- **Prevention:** a corrupted .bss pointer at boot: look at what lies next
  to the boot stack first. Rust moves are memcpy's on the stack.

### Long lines on the arm64 serial console never arrived (2026-12-25)

- **Symptom:** Debian arm64 on IR0: a shell command over 256 bytes typed on
  the serial console never ran; the echo stopped at byte 256.
- **Root cause:** the PL011 handler acknowledged the interrupt first and
  read at most 256 bytes. QEMU raises RX for a byte that arrives, never for
  bytes still queued, so the rest of the line waited for ever.
- **Fix:** drain until the FIFO is empty, acknowledge, drain again if a byte
  slipped in.
- **Prevention:** with an emulated UART, acknowledge only an empty FIFO; a
  per-interrupt byte cap needs the hardware to re-raise for what is left.
- **Trap met on the way:** the serial harness waited for a token that the
  echo of the typed command already contained, so it killed QEMU ~30 s
  later; under TCG that looked like a guest reset. Make the token in the
  command differ from the one in its output (`"@@""rc0"`).

### The boot code left its CPU and never came back (2026-12-28)

- **Symptom:** `smoke-x86-usb-hid` stopped after the first console line,
  before "/sbin/init loaded", in two gates out of four. Every CPU idle.
- **Why it was hard:** 0 hangs in 170 boots with KVM, about 1 in 55 under
  TCG, which is what that gate uses. All CPUs halted looks like a lost
  interrupt.
- **Root cause:** the boot code ran on a stack that was no task's. When
  another CPU held a mutex it wanted, `schedule()` switched away and had
  nowhere to save it.
- **Found by:** QEMU's `gdbserver` on a hung VM, listing every task and each
  CPU's stack: init created but never queued, and CPU 0 in the idle task's
  own stack instead of `kmain()`.
- **Fix:** the boot code is the boot CPU's idle task (Linux `init_task`),
  and its waits halt the CPU.
- **Trap met on the way:** the first fix waited by calling `schedule()` in a
  loop. The new test passed, but took 20 s under TCG: the loop kept the timer
  interrupt out of the CPU that runs the timers. Read how long a test took,
  not only whether it passed.
- **Prevention:** `sched.boot_blocks`, with a time limit. Repeat a failure
  with the gate's own accelerator before calling it a one-off.

### fork(2) failed with swap still free (2026-12-28)

- **Symptom:** a machine asked for more memory than it has fell apart:
  fork(2) answered ENOMEM and system calls EFAULT, at random, instead of the
  machine swapping or killing a program.
- **Why it was hard:** three causes with one look. Each fix alone left the
  symptom, only rarer.
- **Root cause:** page faults took the last frame, so the kernel had none for
  the page tables and buffers that swapping out takes; a `GFP_KERNEL`
  allocation gave up where Linux waits; and a copy to user memory did not
  reclaim at all.
- **Fix:** a reserve that programs cannot take (Linux's min watermark), an
  allocation that goes on while there is a process to kill, and an OOM killer
  that waits for no lock (37b17402, 13fa2365, ce9dfce3).
- **Prevention:** `mm_overload_*`. Count the failures over several runs before
  and after: one green run says nothing here.

### Four tasks did less than one (2026-12-28)

- **Symptom:** in the filesystems, 4 tasks on 4 CPUs did a fraction of the
  operations of one task alone.
- **Root cause:** a mutex put to sleep whoever found it taken, even for the
  microsecond its owner needed: each operation paid for a sleep and a wake.
- **Fix:** spin while the owner runs on another CPU (05c5ea65).
- **Trap met on the way:** the next limit was blamed on the heap by reading.
  It was the lock of the frame allocator, taken five times per 4 KB read:
  count the takes of a lock before naming it.
- **Prevention:** `smp_fs_scale` prints operations for 1, 2 and 4 tasks. The
  speed of the host varies by two and more: alternate the kernels, compare
  medians and look at the single runs.

### A rename could lose both files (2026-12-28)

- **Symptom:** none seen. Found by reading `vfs_rename()`: it removed the
  target and then moved the file, so a power cut in between left neither
  under the name.
- **Fix:** `i_op->rename` replaces the entry in one write, and what it named
  is freed last (7f9e74c8).
- **Prevention:** the ext2 host test cuts the disk after each write of a
  rename and mounts it again. Any new operation of more than one write gets
  the same cut.

### An arm64 boot hung in the random pool (2026-12-28)

- **Symptom:** about one arm64 boot in 120 hung before its other CPUs came
  up. A dump of one showed the BLAKE2s state with a `buflen` of 0xf392, for a
  block of 64 bytes.
- **Root cause:** the seeding hashed into the pool without its lock and with
  interrupts on, while an interrupt hashes into the same pool.
- **Proof:** the host test runs an interrupt in the middle of every update
  that has them on. That this was the cause of the hangs is inferred from
  the dump: the hang itself was not reproduced on demand.
- **Prevention:** state that an interrupt handler changes is touched only
  under its irqsave lock, at boot too.

### TCP gave wrong bytes, and hung, when frames were lost (2026-12-29)

- **Symptom:** a checked transfer over a link that loses frames gave wrong
  bytes in 12 of 20 runs, with no error, and stood still for ever in about
  1 of 35. On lo, which loses nothing, neither was seen.
- **Root causes:** a read that emptied the receive ring moved its head, and
  what waited out of order past it was read at another place (ccb13242). A
  fast retransmit sent bytes past `max_sent`; the peer acknowledged them,
  and that ACK was refused for ever (c44d6b73). A third, found by reading: a
  zero window was probed only once (ce7b033f).
- **Proof:** a host test for each. A dump of both ends in two hangs gave the
  second: the receiver was one byte ahead of what the sender had sent.
- **Prevention:** `netns_tcp_lossy_link` loses and delays frames between two
  namespaces. A protocol is tested over a link that fails, not only on lo.
