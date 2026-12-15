# SMP scheduler design: lock handover, per-CPU current, staged plan

> **Status:** design, nothing in it is implemented
> **Tree:** `dev` at `f015b917`
> **Inputs:** [`smp-entry-gate.md`](smp-entry-gate.md),
> [`smp-invariants.md`](smp-invariants.md) (SMP-3 lock inventory),
> `scripts/smp_entry_gate/smp_readiness.tsv`, [`../SCHEDULING.md`](../SCHEDULING.md)
> **Source of truth:** `sched/core.c`, `sched/core.h`, `sched/cfs.c`,
> `sched/switch/context_switch.c`, `smp/percpu.c`, `smp/cpu_topology.c`,
> `includes/ir0/percpu.h`, `includes/ir0/spinlock.h`

This note decides how the IR0 scheduler becomes SMP-safe, the Linux way, and
orders the work into stages. Stages `P*` (prep) keep the kernel on one CPU and
are ordinary consolidation work that may land before the SMP entry gate opens,
if the maintainer schedules them. Stages `S*` make the kernel run on more than
one CPU and wait for the gate.

## 1. The problem today

`rq_lock()` (`sched/core.h`) is `irq_save()`. `sched_switch_to()`
(`sched/core.c`) takes it, calls `switch_to(prev, next)`, and the
`rq_unlock(irq_flags)` after the call runs on the *resumed* task's stack with
the flags that task saved when it last switched out. On UP that is harmless
because the "lock" is the CPU's IRQ mask. With a real spinlock it breaks:

- the lock taken by `prev` is released by whatever task resumes, and
  `prev` itself may later resume on another CPU and "unlock" a lock it does
  not hold there;
- nothing marks `prev` as still running its switch-out, so a second CPU can
  pick `prev` (or a reaper can free its stack) before its registers are saved;
- `switch_to()` returns nothing, so the resumed side does not know which task
  it switched away from and cannot finish that task's switch;
- a new task starts at `ret_from_fork` (x86 `switch_x64.asm`, arm64
  `arm64_ret_to_user` in `arch/arm64/sources/switch.c`) and never releases the
  lock at all.

Other single-CPU assumptions in the same path: the global `current_process`,
the static `sched_has_running_context` (`sched/core.c`), the static
`discard_ctx` (`arch/arm64/sources/switch.c`), the global resched flag
`clock_state.sched_resched_pending` (`drivers/timer/clock_system.c`), one
static runqueue per policy (`cfs_rq` in `sched/cfs.c`), and the idle task found
by its `comm` (`cfs_comm_is_idle`, `clock_comm_is_idle`).

`Documentation/SCHEDULING.md` said an SMP build would replace `rq_lock()` in
`smp/` "without touching `sched/`". This design shows that is not possible:
the handover below is core scheduler code. That sentence is corrected in the
same commit as this note; the matching comment above `rq_lock()` in
`sched/core.h` is code and changes with P1.

## 2. Decisions

### D1. Who takes the rq lock and who releases it

Linux: `__schedule()` → `context_switch()` → `prepare_task_switch()` →
`switch_to(prev, next, prev)` → `finish_task_switch(prev)`
(`kernel/sched/core.c`). The CPU that runs `schedule()` takes **its own**
`rq->__lock`. The switch happens on that CPU, so the task that resumes there
(`next`) releases the same lock on the same CPU in `finish_task_switch()`
(`finish_lock_switch()`), on `next`'s stack. A lock is never released on a
different CPU from the one that took it; it is handed from `prev` to `next`.
Lockdep is told by `spin_release()` in `prepare_lock_switch()` and
`spin_acquire()` in `finish_lock_switch()`; IR0's debug owner field records
the owning CPU, not the task, so the handover needs no annotation.

IR0 adopts the same shape:

```text
schedule()
  rq = this_rq(); flags = local_irq_save(); rq_lock(rq)
  next = pick_next_task(rq, prev)
  if next != prev:
      prepare_task_switch(rq, prev, next)   # next->on_cpu = 1
      prev = switch_to(prev, next)          # returns "last"
      rq = finish_task_switch(prev)         # this_rq() again; prev->on_cpu = 0;
                                            # rq_unlock(rq); put dead prev
  else: rq_unlock(rq)
  local_irq_restore(flags)                  # the resumed task's own flags
```

- `switch_to()` returns `last`, the task that ran on this CPU just before the
  resumed one (Linux `switch_to(prev, next, last)`; x86 `__switch_to` returns
  `prev` in `rax`, arm64 `cpu_switch_to` in `x0`). The return value comes from
  the ISA backend: the generic code never reads a register.
- After `switch_to()` returns, nothing saved before the call is reused: not
  `rq`, not `prev`, not the CPU id. Only the task's own stack locals remain
  valid, and `flags` is one: IRQ state belongs to the CPU, and each task
  restores the state it had when it entered `schedule()`. When syscalls become
  preemptible (D10), `schedule()` is entered with IRQs on and the tail becomes
  Linux's unconditional `raw_spin_rq_unlock_irq()`.
- A new task enters through `schedule_tail(prev)` (Linux
  `kernel/sched/core.c`, called from `ret_from_fork`), which calls
  `finish_task_switch(prev)`. Both ISA first-run paths gain that call; it is
  the only scheduler call made from `arch/`.

### D2. What the lock protects during the switch: `on_cpu`

`task_t` gains `on_cpu` (Linux `task_struct::on_cpu`), `on_rq` and `cpu`
(`task_cpu()`). `prepare_task_switch()` sets `next->on_cpu = 1` under the rq
lock; `finish_task_switch()` clears `prev->on_cpu` with a release store
(`smp_store_release`, Linux `finish_task()`), after `prev`'s registers are
saved and before the rq lock is dropped. Any CPU that wants to run or free a
task first waits for `on_cpu == 0` with an acquire load
(`smp_cond_load_acquire(&p->on_cpu, !VAL)` in `try_to_wake_up()`). That is
the guarantee that a task still in its switch-out on CPU A is not resumed on
CPU B and its stack is not freed under it.

### D3. Waking and resuming on another CPU

Linux: `try_to_wake_up()` takes `p->pi_lock`, checks the state, and if
`p->on_rq` is set only flips the state (`ttwu_runnable()`). Otherwise it waits
for `on_cpu`, picks a CPU (`select_task_rq()`), moves the task
(`set_task_cpu()`), and enqueues it under that CPU's rq lock
(`ttwu_queue()` → `ttwu_do_activate()` → `wakeup_preempt()` →
`resched_curr()`, which sends a reschedule IPI when the CPU is remote).
`ttwu_queue_wakelist()` avoids taking a remote rq lock by queueing the task
on the target's wake list and sending an IPI.

IR0 decisions:

- One wake function, `wake_up_process(p)` / `try_to_wake_up(p, state)` in
  `sched/core.c`. Today 42 sites set `PROCESS_READY` and call
  `sched_add` + `sched_promote` + `clock_request_sched_resched` by hand
  (`ipc/ipc.c`, `kernel/futex/futex.c`, `kernel/time/clock_wait.c`,
  `kernel/signals/*.c`, `kernel/process/{wait,fork,create,domains}.c`,
  `fs/io_sys.c`, `drivers/tty/console.c`). They all become one call.
- Blocked tasks leave the runqueue (Linux `deactivate_task()` in
  `__schedule()` when `prev` is not running); today they stay listed and the
  policy skips them. Dequeue-on-sleep is what lets a wakeup choose a CPU.
- Sleep keeps Linux's ordering: `set_current_state(PROCESS_BLOCKED)` (store
  plus full barrier), re-test the condition, `schedule()`. The waker changes
  the condition, then calls `try_to_wake_up()`. `__schedule()` dequeues only
  if the state is still BLOCKED under the rq lock, so a wakeup between the
  test and `schedule()` is not lost.
- First SMP version waits for `on_cpu` and takes the remote rq lock; the wake
  list (`ttwu_queue_wakelist`) is a later optimization with its own test.
- `need_resched` becomes a per-task flag (Linux `TIF_NEED_RESCHED`) set by
  `resched_curr()`; the global `clock_state.sched_resched_pending` goes away.

### D4. Protecting pick_next; one task, one CPU

- Each CPU has a `struct rq` (Linux `struct rq`) holding the lock, `curr`,
  `idle`, `nr_running`, the clock, and the policy's queue (Linux embeds
  `struct cfs_rq cfs`). The policy contract in `sched/core.h` gains an
  `struct rq *` argument; the static `cfs_rq`, `rr` and `prio` queues become
  fields of it. Policies still never see other CPUs.
- `pick_next_task(rq, prev)` runs with `rq`'s lock held and only looks at
  `rq`. A task is queued on exactly one rq, the one named by `task_cpu(p)`.
- `task_cpu(p)` changes only (a) in `try_to_wake_up()` while holding
  `p->pi_lock` with the task off every rq and `on_cpu == 0`, or (b) in
  migration with both rq locks held (`double_rq_lock()`, lower CPU id first,
  Linux `kernel/sched/sched.h`). The load balancer skips running tasks
  (Linux `can_migrate_task()` / `task_on_cpu()`).
- The running task stays queued on its rq (Linux keeps `rq->curr` accounted);
  `on_cpu` marks it as running.
- The scheduling entity is embedded in the task (Linux `sched_entity` in
  `task_struct`). `sched_add()` in all three policies `kmalloc`s a node and
  `sched_remove()` `kfree`s it under `rq_lock` (smp-invariants
  "allocation under lock"); embedding removes every allocation from under the
  rq lock, which is a hard rule from here on.

### D5. Per-CPU current

The global `process_t *current_process` (`kernel/process/registry.c`) goes
away. `process_get_current()` (already declared in `includes/ir0/process.h`,
today `return current_process;`) becomes the only accessor and is derived from
`cpu_local()->current_task` through `task_to_process()`.
`process_set_current()` keeps writing only the per-CPU field.

- Read path: an `asm/current.h` facade per ISA returns the current task in one
  load: x86 `%gs`-relative load of the per-CPU `current_task` (Linux
  `arch/x86/include/asm/current.h`, `this_cpu_read_stable`); arm64 `SP_EL0`
  (Linux `arch/arm64/include/asm/current.h`) if IR0's EL1 stack model frees
  it, else `TPIDR_EL1` per-CPU base plus a load with IRQs masked. A one-load
  read stays correct even if the task migrates right after: it is the same task.
- Consumers on `f015b917`: 81 files, 1131 references. By directory: `kernel/`
  382, `tests/` 295, `fs/` 243, `mm/` 105, `net/` 33, `arch/` 28, `drivers/`
  24, `ipc/` 16, `includes/` 3, `sched/` 2. Extra `extern` copies live in
  `kernel/time/clock_wait.c` and `arch/arm64/sources/exc_early.c`;
  `tests/host/host_pmm_stubs.c` defines its own variable and will stub
  `cpu_local()` instead.
- The rename is mechanical and lands as its own commit; `current_process`
  goes into `scripts/retired_api_names.txt` so arch-guard rejects it.

### D6. Process lifetime across CPUs

`process_t` has no reference count today. `process_reap_zombie_child()`
(`kernel/process/wait.c`) calls `process_destroy()` and `kfree(child)`;
`process_destroy()` (`kernel/process/resources.c`) frees the kernel stack. On
SMP a parent reaping on CPU B can free a child whose final `schedule()` is
still running on CPU A, and a `kill()` on CPU C may hold a pointer from
`process_find_by_pid()`.

Decision (Linux `task_struct::usage`, `get_task_struct()` /
`put_task_struct()`, `put_task_struct_rcu_user()`):

- `process_t` gains a `refcount_t usage` (`<ir0/atomic.h>`). Creation sets it
  to 2: one reference for the registry/parent, one for the scheduler.
- Lookups that return a pointer used after the registry lock is dropped take a
  reference (Linux `find_get_task_by_vpid()`); every such caller puts it.
- Exit: `do_exit()` sets `PROCESS_DEAD` (Linux `TASK_DEAD`) and calls
  `schedule()` one last time. `finish_task_switch(prev)` on the next task sees
  `prev` dead, and **after** dropping the rq lock frees the kernel stack (Linux
  `put_task_stack()`) and drops the scheduler reference. This is the release
  point; it never runs under the rq lock, so `kfree` there does not nest
  `heap_lock` inside it.
- Reap (`wait4`, or autoreap of threads) drops the registry reference (Linux
  `release_task()` → `put_task_struct_rcu_user()`); it frees no stack. The
  memory goes when the last reference drops, whichever CPU drops it.
- IR0 has no RCU. Until it does, lookups hold `process_registry_lock()` while
  taking the reference, and the final free is direct, not `call_rcu()`.
- This also unblocks `zombie-until-init`: a thread can release itself at exit
  because its stack is freed by the next task, not by a reaper.

### D7. Idle tasks, AP bring-up, big lock first

- **Idle per CPU.** `rq->idle` (Linux `init_idle()`, `idle_sched_class`) is
  never queued; `pick_next_task()` returns it when the policy has nothing.
  The boot CPU's idle task is the boot thread (Linux `cpu_startup_entry()`
  in `start_kernel()`); APs get theirs from `fork_idle()` before bring-up. The
  `comm == "idle"` predicates (`sched/cfs.c`, `drivers/timer/clock_system.c`)
  are deleted: a user process may call itself `idle` (`prctl(PR_SET_NAME)`)
  and must be scheduled like any other. `kernel_idle_loop()` tests
  `need_resched()` instead of `sched_count_runnable() > 1`. The idle polls
  run on the boot CPU only until their drivers are interrupt-driven.
- **AP bring-up** is generic in `smp/` (`cpu_up()` → arch `__cpu_up(cpu,
  idle)`, Linux `kernel/cpu.c`, `bringup_cpu()`), ISA work in `arch/`:
  - x86_64: enumerate LAPIC ids from the ACPI MADT; INIT, SIPI, SIPI to a
    low-memory real-mode trampoline (Linux `arch/x86/kernel/smpboot.c`
    `do_boot_cpu()`, `wakeup_secondary_cpu_via_init()`,
    `arch/x86/realmode/rm/trampoline_64.S`); the AP loads its own GDT/TSS/IDT,
    sets `GS_BASE` to its per-CPU area, enables its LAPIC timer
    (`start_secondary()`).
  - arm64: enumerate `/cpus` from the DTB (`enable-method = "psci"`);
    `PSCI CPU_ON(mpidr, entry, ctx)` over the conduit already parsed into
    `arm64_board.psci_conduit` (Linux `arch/arm64/kernel/psci.c`
    `cpu_psci_cpu_boot()`, `smp.c` `secondary_start_kernel()`); the AP sets
    `TPIDR_EL1`, its GIC CPU interface and its timer. QEMU `virt` uses HVC,
    Raspberry Pi 5 TF-A uses SMC.
  - Both end in `set_cpu_online(cpu)` and the AP's idle loop.
- **Big lock first.** The first SMP stage serializes all kernel execution
  with one global lock (historical Linux BKL, `lock_kernel()`): taken at
  kernel entry from user mode (syscall, exception, IRQ from EL0/ring 3) and
  when an idle loop with work to run leaves `cpu_idle()`, released at return
  to user and before `cpu_idle()`. An AP with nothing to run (until S4) never
  takes it: grabbing it on every tick starved the CPU in the kernel (three
  spinning APs made PIO disk waits time out under `-smp 4`). `schedule()` drops it before `switch_to()` and the resumed
  task takes it back (Linux `release_kernel_lock()` / `reacquire_kernel_lock()`); it is not on the order checker's held-lock stack. Hardware IRQs taken in kernel mode do not take it; their
  handlers already use `ir0_spin_lock_irqsave`. IPI handlers (reschedule, TLB
  flush) never take it. Fine-grained locks then replace it subsystem by
  subsystem (scheduler first, then mm, fs, net, drivers), each with a stress
  test, until no path needs it and it is deleted.

### D8. Lock order

Outermost first. A path may skip levels, never go back up.

| Level | Locks | Note |
|---|---|---|
| 0 | big kernel lock | S3 only; deleted at the end of S6 |
| 1 | `process_registry_lock()` | Linux `tasklist_lock` |
| 2 | subsystem object locks: `named_fifo_lock` → `pipe_lock`; `dns_lock` → `udp_lock`; `input_lock` → `evdev_lock` / `mousedev_lock` / `kbd_lock`; `ipc_lock`, `tty_lock`, `tcp_lock`, the other net and fs locks | nests from smp-invariants |
| 3 | wait-queue lock (per `wait_queue_t`, Linux `wait_queue_head::lock`) | today the global `ipc_lock` |
| 4 | `p->pi_lock` | Linux `task_struct::pi_lock` |
| 5 | `rq->lock`; two rqs in CPU-id order | Linux `double_rq_lock()` |
| 6 | `swap_area_lock`, `reclaimer_lock` | |
| 7 | `heap_lock`, then `pmm_lock`, then `timer_lock`, then `tk_lock` (timekeeper) | leaves |
| 8 | `klog_console_lock` | innermost: any path may log; Linux `console_lock`/`logbuf_lock` |

Rules:

- Wakeups from levels 2–3 are allowed (Linux takes `pi_lock` and the rq lock
  inside `wq_head->lock`), but the preferred form is Linux's `wake_q`: collect
  the tasks under the subsystem lock, wake them after dropping it, as
  `wait_queue_wake_one()` (`ipc/ipc.c`) already does.
- Nothing allocates or frees under levels 4–5 (D4, D6). Allocation under
  levels 1–3 and 6 is allowed only because `heap_lock`/`pmm_lock` are leaves
  and `kmalloc` never sleeps nor wakes; if reclaim ever wakes a task from
  `kmalloc`, that changes. Current `kmalloc` sites (smp-invariants):
  `named_fifo_lock`, `swap_area_lock`, `dns_lock` (across
  `udp_register_handler()`), and `rq_lock` (removed by P4); P6 moved the
  `arp_lock` and `udp_lock` ones before the lock.
- Done in P6: `pmm_owner_audit()` no longer calls `process_find_by_pid()`
  (level 1) under `pmm_lock` (level 7); it copies owner pids in batches,
  drops `pmm_lock`, then looks them up.
- Done in P6: no recursive acquisition. `ipc_purge_waiters_for_process()` and
  `sock_icmp_release()` call static "lock held" helpers; the public
  functions stay the one entry point.
- Done in P6: `files_struct`, `mm_struct` and `sighand_struct` count
  references with `refcount_t`; their locks are gone from the order.
- Done in P7: every `ir0_spinlock_t` is defined with its level
  (`IR0_SPINLOCK_INIT`, arch-guard `[spinlock-level]`); level 2 splits
  into 2a (`input_lock`, `dns_lock`, `sock_udp_lock`, which hold another
  level-2 lock), 2b and 2c (`keymap_lock`, a leaf taken under the 2b
  `kbd_lock`). With `CONFIG_DEBUG_LOCK_ORDER` a stack of held locks (per CPU) makes
  a lower-or-equal acquisition, or a lock held across a context switch,
  panic (smp-invariants "Lock-order checker"). The rq lock gets level 5
  when it becomes an `ir0_spinlock_t` in `sched/core.h`.
- `smp-invariants.md` stays the inventory; the order lives here and moves
  there once P7 enforces it.

### D9. IPIs and TLB shootdown (interface only)

- `smp/` exports `smp_send_reschedule(cpu)` and
  `smp_call_function_single(cpu, fn, info, wait)` /
  `smp_call_function_many(mask, fn, info, wait)` (Linux `kernel/smp.c`). The
  ISA sends the IPI behind `arch_send_call_function_ipi_mask()`: x86 LAPIC
  ICR, arm64 GIC SGI (GICv2 `GICD_SGIR` on QEMU `virt` and the Pi 5 GIC-400).
- A synchronous cross-call is never sent with IRQs off (Linux warns in
  `smp_call_function_many_cond()`): two CPUs doing it at once deadlock. That is
  why D10 comes before shared address spaces.
- TLB: common mm already calls `mm_tlb_sync_page(root, va)` /
  `mm_tlb_sync_all(root)` (`<ir0/tlb_sync.h>`). Their SMP backend flushes on
  every CPU in the mm's CPU mask (Linux `mm_cpumask()`, set in `switch_mm()`):
  x86 by IPI (Linux `flush_tlb_mm_range()`, `arch/x86/mm/tlb.c`), arm64 with
  broadcast `TLBI ...IS` plus `DSB ISH` and no IPI (Linux
  `arch/arm64/include/asm/tlbflush.h`). Callers do not change.

### D10. Preemptible syscalls

x86 `SFMASK` clears IF on `syscall` (`arch/x86-64/sources/interface.c`) and
nothing sets it again; arm64 runs SVC handlers with `DAIF.I` set. A tick never
lands in a syscall, so `stime` is always 0, IRQ latency is the length of the
longest syscall, and on SMP a CPU in a long syscall cannot answer an IPI.

Target is Linux `PREEMPT_NONE`: IRQs on in syscalls, rescheduling only at
`exit_to_user_mode()` and explicit `schedule()`. No kernel preemption, so no
`preempt_count` yet. Order:

1. Audit what syscalls protect only by IRQs being off: the `global_state.tsv`
   inventory (SMP-0) plus every `irq_save()` outside `spinlock.h`. Each gets a
   named `ir0_spin_lock_irqsave` lock or a per-task owner.
2. `schedule()` already works with either IRQ state (D1 restores the task's
   own flags), so blocking syscalls do not change.
3. Enable IRQs after the entry frame is saved (x86 `sti` after the stack
   switch in `syscall_64.asm`; arm64 unmask `DAIF.I` after the SVC frame
   save), mask them again before the exit restores user registers.
4. The tick charges `stime` when it interrupts kernel mode on behalf of a task
   (Linux `account_process_tick(p, user_tick)` from the IRQ frame mode).
5. Switch `schedule()`'s tail to `raw_spin_rq_unlock_irq()` semantics.

Unblocks: real `stime` (`irq-off-syscalls`), IRQ latency during long I/O, and
cross-CPU IPIs (D9), which S4 requires.

## 3. Stages

Each stage: code, invariant, proof. Proof runs on both ISAs; `-smp N` means
QEMU `-smp 2` and `-smp 4` on x86_64 and arm64 `virt`.

| Stage | Code | Invariant | Proof | Before gate |
|---|---|---|---|---|
| P1 handover | `switch_to()` returns `last` (both ISA backends); `prepare_task_switch()`, `finish_task_switch()`, `schedule_tail()` in `sched/core.c`; `ret_from_fork` paths call `schedule_tail()`; `on_cpu`, `cpu`, `on_rq` in `task_t`; per-CPU `sched_has_running_context` and arm64 `discard_ctx` | the rq lock is released by the task that resumes, on the CPU that took it; `prev->on_cpu` clears only after its context is saved | ktest `sched_finish_switch`: every switch runs `finish_task_switch(last)` once with `last` the real predecessor, including a fork child's first run; QEMU boot gate | yes |
| P2 current | delete `current_process`; `process_get_current()` from `cpu_local()->current_task`; `asm/current.h`; host stub; retired name | `current` is a per-CPU value with one writer, `process_set_current()` | arch-guard rejects `current_process`; `make test-fast`; QEMU boot on both ISAs | yes |
| P3 wakeup | `try_to_wake_up()` / `wake_up_process()`; 42 open-coded sites converted; dequeue on block; per-task `need_resched` | one function makes a task runnable; a wakeup between condition test and `schedule()` is not lost | ktest: wake issued between `set_current_state()` and `schedule()` returns without sleeping; arch-guard: `PROCESS_READY` assigned only in `sched/` | yes |
| P4 struct rq | `struct rq` with the policy queue embedded; policy contract takes `struct rq *`; sched entity embedded in `task_t`; `rq->idle`; comm predicates deleted | no allocation under the rq lock; idle is chosen by position, not name | selftest: a process named `idle` (`PR_SET_NAME`) spinning gets CPU time while another spins (expected red today); `sched_selftest` for each policy | yes |
| P5 lifetime | `refcount_t usage` in `process_t`; get/put on lookups; stack freed and scheduler ref dropped in `finish_task_switch()`; reap drops only the registry ref; threads autoreap | a task's stack and `process_t` outlive its last switch-out | ktest with a KTM checkpoint: reap before the dead task's `finish_task_switch` does not free it; fork/exit/wait loop with pmm audit clean | yes |
| P6 locks | remove the two recursive acquisitions; fix the `pmm_owner_audit` inversion; refcount locks to `refcount_t`; move the easy allocations out (`arp`, `udp`) | no lock is taken twice; order D8 holds | existing ktests; red/green per recursion fix | yes |
| P7 lock order check | debug-only order checker in `includes/ir0/spinlock.h`: each lock has a level, acquiring a lower level panics (lockdep-lite) | D8 is enforced, not just written | ktest that takes two locks in reverse order panics in the debug build; full selftest run clean with the checker on | yes |
| P8 preemptible syscalls | D10 steps 1–5 | IRQs are on in syscalls; `stime` is charged | selftest: `getrusage(RUSAGE_SELF).ru_stime > 0` after a syscall-heavy loop (red today); LTP `getrusage*` on both ISAs | yes |
| S1 SMP backends | `CONFIG_SMP`: ticket/queued spinlock in `smp/` + `<ir0/atomic.h>`; per-CPU areas (x86 `GS_BASE`, arm64 `TPIDR_EL1`); `cpu_id()`; `rq_lock(rq)` on a real lock | the lock owner is a CPU; `cpu_local()` is per CPU | host test of the spinlock; `CONFIG_SMP=y` boots on `-smp 1` both ISAs | no |
| S2 AP bring-up | `smp/` `cpu_up()`; x86 MADT + INIT-SIPI-SIPI; arm64 DT + PSCI `CPU_ON`; `fork_idle()`; per-CPU timer | every AP reaches its idle loop; APs run no tasks | selftest reads `/sys/devices/system/cpu/online` = `0-N`; `-smp N` boot gate | no |
| S3 big lock | `lock_kernel()`/`unlock_kernel()` (`smp/kernel_lock.c`): taken at syscall entry, user exceptions, IRQ exit work from user mode, `schedule_tail()`, the idle loops on leaving `cpu_idle()` and by the boot thread from `smp_init()`; released by `switch_to_user*()`, the syscall and exception returns, `schedule()` before the switch (retaken on resume) and before `cpu_idle()`; device registration on the boot CPU before `cpu_up()`; user tasks stay on the boot CPU (D9) | at most one CPU runs kernel code outside IRQ handlers | every `lock_kernel()` checks it is the only holder: with the ticket lock removed it fires at boot under `-smp 4` (red), with it QA ktests and conformance pass on both ISAs under `-smp 4`; conformance `proc_fork_exit_wait_loop` (fork/exit/wait ×1000) | no |
| S4 IPIs + TLB | `smp_send_reschedule()`, `smp_call_function_*()`; `mm_cpumask`; SMP backend of `mm_tlb_sync_*`; user tasks unpinned | no CPU uses a stale translation after `munmap`/`mprotect` returns | selftest: thread on CPU 1 touches a page that a thread on CPU 0 unmapped, gets `SIGSEGV`; LTP `mmap*`, `mprotect*` under `-smp N`; N CPU-bound tasks land on different CPUs (`/proc/self/stat` field 39) | no |
| S5 per-CPU rq | rq lock replaces the big lock in `sched/`; remote `try_to_wake_up()`; `double_rq_lock()`; `sched_setaffinity`; simple pull balancing; later `ttwu_queue_wakelist` | D4: a task is on one rq and runs on one CPU | futex ping-pong across CPUs ×10⁶ without a lost wakeup; LTP `sched_setaffinity01`, `sched_getaffinity01` | no |
| S6 fine-grained | per-subsystem locks replace the big lock: mm, fs, net, drivers; then delete it | D8 with no level 0 | per subsystem stress under `-smp 4`; full LTP subset on both ISAs | no |

S2 status: landed. `smp_init()` (`smp/smpboot.c`) runs after interrupts are
on; x86 starts APs through a trampoline at 0x8000 with one TSS per CPU in a
shared GDT and a LAPIC timer on vector 0xec; arm64 starts them with PSCI
`CPU_ON` over the device-tree conduit, opens the banked GICv2 PPIs and arms
the generic timer. An AP's tick only counts (`local_timer_ticks`, idle time
in `/proc/stat`). Gate: `smp-config-x86` / `smp-config-arm64` run with
`QEMU_SMP=4`; the conformance runner requires `Brought up 4 CPUs` and
`SMP_AP_TIMER_OK`, and `sysfs_cpu_lists` requires online == present. The
syscall scratch words and RSP0 are per CPU only once APs run tasks (S3).

S4 status: landed (`smp/smp.c`, `mm/paging/tlb_sync.c`).

S5 status: `sched/core.c` has one `struct rq` per CPU and user tasks run on
every CPU. Differences from the plan above: no `double_rq_lock()` (a moving
task is off both queues in between, so two rq locks are never held) and no
`ttwu_queue_wakelist`. The idle loop and an exit to user mode with no work
pending do not take the big lock; syscalls still do, so kernel code of two
tasks does not run at once until S6. Proof: the `smp_*` conformance cases
(`tests/conformance/cases_smp.c`) under `QEMU_SMP=4`.

S6 status: in progress. The big lock is optional per entry: `schedule()`
takes it back only for a task that held it (`task_t::big_lock`). Without it
run the page faults on anonymous memory and the calls listed in
`syscall_runs_unlocked()` (`kernel/entry/syscall_dispatch.c`); a call joins
the list when everything it reaches has a lock of its own. Locks in place:
the registry lock for exit, reaping and calls that name another task,
`task_lock()`, `mmap_lock`, `futex_lock`, the epoll mutex, `vfs_fs_op_lock`.
Still under the big lock: file descriptors and open files, pipes, the page
cache, swap, reclaim, signal delivery, net and the drivers.

Descriptors (next step). Today `fd_entry_t` is the open file: every dup and
fork copies its type, flags and offset, so no lock can guard them and
`F_SETFL` is not seen through a dup (`fs_dup_shares_status_flags`). Target,
as Linux:

- `struct file`: refcount, status flags, position with its own mutex, the
  operations of its class and the object behind it. dup, fork and
  `SCM_RIGHTS` take one reference; the last put releases the object.
- `fd_entry_t`: a `struct file *` and `FD_CLOEXEC`, nothing else.
- `files->file_lock` guards the table. A call takes a reference with
  `fget()` under it, works on the file without it and drops it with `fput()`,
  so a close on another CPU cannot free a file in use.
- Then read, write, poll, dup, close and fcntl leave the big lock for the
  classes whose object has a lock: pipe, eventfd, timerfd, epoll.

## 4. Readiness rows

`scripts/smp_entry_gate/smp_readiness.tsv` rows and the stage that pays them:

| Row | Stage |
|---|---|
| `irq-off-syscalls` | P8 |
| `global-rq-lock` | P1, P4, S5 |
| `zombie-until-init` | P5 |
| `device-registration-unlocked` | S3 (registration before `cpu_up()`), S6 (lock) |
| `global-state-hygiene` | input to P8 step 1 and S6 |
| `rq-lock-handover` (new) | P1 |
| `current-process-global` (new) | P2 |
| `open-coded-wakeup` (new) | P3 |
| `idle-by-comm` (new) | P4 |
| `process-refcount` (new) | P5 |
| `recursive-locks` (new) | P6 |
| `fs-ops-path-strings`, `no-wx`, `arm64-ips-40bit` | not scheduler work |
