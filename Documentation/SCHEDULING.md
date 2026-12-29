# IR0 Scheduling

> **Última verificación:** 2026-11-09
> **Fuente de verdad:** `includes/ir0/sched.h`, `sched/core.h`, `sched/core.c`,
> `sched/idle.c`, `kernel/futex/futex.c`,
> `sched/rt.c`, `sched/syscalls.c`, `sched/rr.c`, `sched/prio.c`,
> `kernel/time/clock_wait.c`, `fs/io_sys.c`,
> `kernel/entry/syscall_dispatch.c`, `kernel/signals/signals.c`

IR0 scheduling is one core plus one policy file chosen at build time from
Kconfig. There is no run-time dispatch.

## Selection Model

- Portable API: [`includes/ir0/sched.h`](../includes/ir0/sched.h):
  `schedule()`, `sched_switch_to()`, `sched_take_resched()`, `set_user_nice()`,
  `set_cpus_allowed()`, `sched_remove()`, `sched_promote()`, `sched_count_runnable()`,
  `sched_policy_name()`, `sched_selftest()`.
- Core: [`sched/core.c`](../sched/core.c) owns `schedule()` (pick, then
  switch), the context switch and the reschedule check.
- Policy contract: [`sched/core.h`](../sched/core.h) (private to `sched/`).
  A policy implements its `policy_*()` operations. Policies never include or
  call each other.
- Real-time class: [`sched/rt.c`](../sched/rt.c), above whichever policy is
  linked; see "Real-time tasks" below.
- Runqueue lock: `rq_lock()` / `rq_unlock()` in `sched/core.h`; see "Several
  CPUs" below.

### Policies

| `CONFIG_SCHEDULER` | Name (`sched_policy_name`) | Policy object |
|--------------------|-----------------------------------|----------------|
| `rr` | `round_robin` | `sched/rr.o` |
| `prio` | `priority` | `sched/prio.o` only |
| `cfs` (default) | `cfs` | `sched/cfs.o` (nice-weighted vruntime in a red-black tree per runqueue) |

Choose the policy one of two ways; both link the matching object:

- `make menuconfig` (Kernel options), or `python3 scripts/kconfig/menuconfig.py --set SCHEDULER=<name>`.
- Uncomment `#define IR0_SCHEDULER "<name>"` in `config.h`. It wins over `.config`.

The Makefile links exactly one policy object, looked up by name
(`sched-policy-<name>`; a new policy is one line plus `sched/<name>.c`).
Each policy file asserts `SCHED_POLICY_LINKED("<name>")` (`sched/core.h`), so
a linked object that disagrees with the C macro `CONFIG_SCHEDULER` fails the
build. The default (`cfs`) is set once, in `setup/Kconfig`. `sched_selftest()` checks the
real-time queue and then the linked policy (`policy_selftest()`);
`kernel/boot/boot_init.c` prints `SCHED_POLICY_OK`, or stops the boot.

### Real-time tasks

`sched_setscheduler(2)` gives a task `SCHED_FIFO` or `SCHED_RR` with a priority
from 1 to 99. `sched/syscalls.c` holds the rules (`RLIMIT_RTPRIO`, `RLIMIT_NICE`,
`CAP_SYS_NICE`), `sched/rt.c` the queue of each CPU, a tree by priority.

- `pick_next_task()` asks this class first and the linked policy after.
- `SCHED_FIFO` runs until it sleeps, yields or a higher priority wakes;
  `SCHED_RR` also gives way to its equals every 100 ms.
- Of each second the class uses at most 950 ms while another task waits on
  that CPU, as Linux does by default. The two sysctls of Linux are not there.
- A wake takes the allowed CPU whose first task has the lowest priority. A
  real-time task that waits behind another one moves only when a CPU goes
  idle, not when it turns to a fair task (Linux `pull_rt_task()`).
- `SCHED_BATCH` is as `SCHED_OTHER`; `SCHED_IDLE` weighs 3 in CFS and takes the
  lowest band of `prio`. `SCHED_DEADLINE` is EINVAL. `RLIMIT_RTTIME` is kept
  and not enforced.

### Several CPUs

Each CPU has its own `struct rq` with its own spinlock and policy queue; a
task is queued on one at most, the one `task.cpu` names. The scheduler needs
no other lock.

- The rq lock is held across `switch_to()`; the task that resumes on that CPU
  releases it in `finish_task_switch()`, after it cleared the previous task's
  `on_cpu`. A task that left its queue is therefore off its CPU for whoever
  holds that lock.
- A wakeup and a fork choose the allowed CPU with the fewest queued tasks and
  interrupt it (`smp_send_reschedule()`).
- An idle CPU pulls a waiting task from the busiest one before it sleeps, and
  again on every tick (`sched_pull_task()`).
- `sched_setaffinity(2)` moves a waiting task at once. A running one leaves
  the CPU it lost in its next `schedule()`, and `finish_task_switch()` queues
  it on another: nobody runs on its stack by then.
- Two rq locks are never held together. A task that moves is READY and off
  both queues in between, so no waker and no puller takes it.

CPU bring-up, per-CPU areas and cross-CPU calls live in `smp/`; interrupt
controllers and the secondary entry code under `arch/<isa>/`. Design and
pending stages:
[`ai_driven_dev/smp-scheduler-design.md`](ai_driven_dev/smp-scheduler-design.md).

## Blocking syscalls and signals

A blocking syscall sleeps on its own kernel stack (Linux `wait_event`):
it sets `PROCESS_BLOCKED`, re-tests its condition and `signal_pending()`,
and calls `schedule()`. A wake source sets `PROCESS_READY`; so does
`send_signal()` for a blocked target. A sleep ended by a signal returns
`-ERESTARTSYS` (read/write on pipes and ttys, wait4, futex),
`-ERESTARTNOHAND` (pause, rt_sigsuspend, and select, pselect6 and ppoll, which
write back the time that is left), `-ERESTART_RESTARTBLOCK` (nanosleep,
poll and futex with a timeout: without a handler `restart_syscall(2)` waits on
until the same deadline) or `-EINTR` (epoll_wait).

An interrupt that came from userspace runs the same exit work
(`irqentry_exit_to_user_mode()` in [`kernel/irq/entry.c`](../kernel/irq/entry.c),
Linux `irqentry_exit_to_user_mode()`), called by the ISA after the EOI and
`cpu_local_irq_leave()` (x86 `isr_handler64`, arm64 `arm64_exc_irq_el1`):
a pending reschedule sleeps in `schedule()` (a task spinning in userspace
is preempted at the timer quantum), and a deliverable signal goes through
`do_signal()` with the interrupted context, then the task returns through
its full user state as `rt_sigreturn` does.

The syscall exit (`exit_to_user_mode()` in `syscall_dispatch.c`, Linux
`syscall_exit_to_user_mode()`) stores the result in the task's syscall
frame, sleeps in `schedule()` when a reschedule is pending, and calls
`do_signal()`: it restarts the call (`syscall_frame_restart()`) or turns it
into `EINTR` per `SA_RESTART`, and points the frame at the handler. The ISA
exit then returns through that frame (`syscall_restore_exit_regs()`).

No sleeper polls. The producer wakes it: the timer IRQ fires clock and
poll timeouts ([`kernel/time/clock_wait.c`](../kernel/time/clock_wait.c),
`ir0_clock_wait_fire_due()` from `clock_tick()`), pipe I/O and close call
`pipe_wake_all()`, the keyboard path wakes tty and stdin readers,
`ir0_futex_wake()` wakes futex waiters (the waiter lives on the sleeper's
kernel stack, Linux `futex_q`). Locks that may sleep (a mutex)
queue the contender on a wait queue. `clock_sleep()` is the
`msleep_interruptible()` of drivers; `udelay()` (`<ir0/delay.h>`) is the
bounded hardware delay.

## Idle task

[`sched/idle.c`](../sched/idle.c) runs `kernel_idle_loop()`: enable IRQs,
poll the devices that may not interrupt (NIC, Bluetooth HCI UART, PS/2;
builds without networking or Bluetooth link no-op stubs, so there is no
`#if`), run a woken task if one is READY, otherwise halt in `cpu_idle()`
until the next interrupt. The runnable check runs with IRQs masked and
`cpu_idle()` unmasks them and sleeps as one step (x86 `sti; hlt`, arm64
`wfi` before unmasking), so a wakeup between check and sleep is never
lost. Sleeping tasks never run the idle poll.

`cpu_relax()` is retired. The only low-power stop besides `cpu_idle()` is
`cpu_sleep()` in `<ir0/cpu.h>`, used only by panic's final stop and
`machine_halt()` (reboot HALT); a failed reboot/power-off or a returning
kexec entry is a `panic()`. arch-guard `[no-busy-wait]` rejects any other
caller.

## Runtime Characteristics

- Scheduling integrates with process and signal handling.
- Queue mutation paths are serialized by `rq_lock()`.
- Context switch follows Linux: `schedule()` → `sched_switch_to()` →
  `switch_to(prev, next)` → arch `__switch_to()`. Every task sleeps on its
  own kernel stack and continues when `switch_to()` returns; userspace is
  re-entered only through the task's syscall/exception exit (first run:
  `switch_to_user_task()`, Linux `ret_from_fork`). The boot code is the
  boot CPU's idle task (`boot_sched_start()`, Linux `init_task`).
- FP/SIMD registers are per-task state (Linux x86 `fpu`, arm64
  `fpsimd`). The kernel is built without FP/SIMD code, so the live
  registers always belong to the current task: the arch `__switch_to()`
  saves them into the outgoing task and loads the incoming one's
  (eager switching, `arch/<isa>/sources/fpu.c` behind
  `<ir0/fpu_backend.h>`). A fork child starts with its parent's registers,
  `execve` resets them (`fpu_flush_thread()`), and the signal frame keeps
  the interrupted registers for `rt_sigreturn` (x86-64: the XSAVE image
  with x87, SSE and AVX, marked with `FP_XSTATE_MAGIC1/2` as Linux does,
  or the FXSAVE image on CPUs without XSAVE; arm64: an `fpsimd_context`
  record).

## Strengths

- Portable callers never include `sched/` headers.
- Policy selection is Makefile object selection.
- Priority bands are a real separate policy (not a wrapper of RR).
- Blocked syscall sleeps yield without nested schedule storms.

## Weak Points

- CFS keeps one linked runqueue and scans it on every pick (no tree).
- SMP-oriented scheduling is not the current baseline.

## Related

- Mandocs: [`mandocs/en/scheduler.md`](mandocs/en/scheduler.md)
- Decoupling map: [`DECOUPLING.md`](DECOUPLING.md)
