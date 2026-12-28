# IR0 hosted: the kernel as a Linux process

> **Status:** H0 to H5 done: the kernel tests, plain, with UBSan and with
> ASan, are a gate (`hosted-tests`), and user processes run: the conformance
> suite as init (`make ir0-conformance-hosted`, a full gate, on one CPU and
> on four), and an OpenRC root to its login. x86-64 hosts.
> **Inputs:** `arch/template/port.h`, [`ktm.md`](ktm.md),
> [`rules/ir0-source-layout.md`](rules/ir0-source-layout.md)

IR0 runs as a program of the host. Its generic code is the one that boots on
hardware; what changes is who provides the CPU, the MMU, the timer and the
devices. The purpose is to debug and test the kernel with the tools of the
host, on every ISA. QEMU and hardware stay the reference for interrupts, DMA,
firmware, real page tables and memory ordering.

## Use

```bash
make hosted                                  # build/hosted/ir0
build/hosted/ir0 mem=512M smp=4 disk=root.img root=/dev/vda
gdb -ex 'handle SIGALRM nostop noprint pass' --args build/hosted/ir0
build/hosted/ir0 ktm=/tmp/ir0.sock &
python3 tests/tools/ktm_link.py /tmp/ir0.sock run mm.vma -- snapshot -- events
make hosted-tests                            # the kernel-tests suite, plain, with UBSan and with ASan
make hosted-run PROFILE=custom               # the root disk `make run` boots (scripts/root_disk.sh)
```

`mem=`, `smp=` (CPUs, 1 by default) and `disk=` (up to eight, `/dev/vda`
on) are the machine; every other
argument is the command line of the kernel. With `ktm=` the kernel answers that socket
before init, until the client leaves (Linux `kgdbwait`). Without a root that
has an init, the boot ends in the panic that says so. A panic shows its callers with file
and line (`addr2line`) and ends the program with status 1; power off, with 0.
`hosted-run` writes to the disk it boots, as `make run` does: give it a copy
to keep the image as it was.

`HOSTED_SAN=address` or `undefined` with `make hosted` builds
`build/hosted-<sanitizer>/ir0` with that sanitizer;
`make ir0-conformance-hosted HOSTED_SAN=address QEMU_SMP=4` runs the suite on
it. The marks are `<ir0/kasan.h>`: of the heap only what a caller
asked for is clean, and a free page frame is not. ASan does not see a frame
or a block after it is given out again, there is no quarantine, nor the Rust
code, which is not instrumented.

## What we take, and from whom

| System | We take | We leave |
|--------|---------|----------|
| User Mode Linux | The structure. A port in two halves: one built with the kernel's headers, one with the libc of the host. Signals as interrupts, a file as RAM, one host process for each guest address space, SECCOMP instead of ptrace to catch system calls (its merge for 6.16 starts that move). | ptrace as the way in: it would take from GDB the processes we want to debug. A separate architecture name. |
| NetBSD rump kernels | The narrow hypercall table (`rumpuser(3)`), with the rule that a call that blocks gives up the CPU first. Running part of the kernel in a test, with no guest process at all: that is H2. | Factoring the kernel in independent components. |
| DragonFly vkernel | The warning. It rested on a host feature made for it, `MAP_VPAGETABLE`, and stopped working in 2021 when the host removed it. | Anything the host does not already promise to programs: we use `mmap`, `memfd`, signals, timers and seccomp. |

## Shape

`ARCH` stays the ISA; hosted is a **platform**, `scripts/make/platform/hosted.mk`
beside `pc.mk` and `dt.mk`. The guest runs the instructions of the host CPU,
so signal frames, ELF, syscall numbers and page table entries are those of
`arch/<isa>` as they are.

```
generic kernel (unchanged)
arch/<isa>            what is only layout or numbers: PTEs, ELF, sigcontext
arch/hosted/          kernel headers: context switch, IRQ flag, map, console
arch/hosted/host/     libc headers: mmap, threads, signals, sockets, seccomp
```

The last two talk through one header with only integers and pointers,
`host.h`. The kernel and libc define the same types differently and cannot
meet in one file.

Measured on x86-64 (default configuration): generic code calls **125** symbols
of `arch/x86-64`. About 30 are page table entries and layouts that work as
they are; the rest is what a port writes.

| Service | On the host |
|---------|-------------|
| RAM | a `memfd`, mapped once as the direct map (base from `asm/memory.h` of hosted: the kernel half of the address space is not ours) |
| kernel heap, `ioremap` | the same file; no device registers |
| `irq_save` / `irq_restore` | a flag for each CPU; a signal that finds it set stays pending |
| timer | `timer_create()` to the thread of the CPU (`SIGEV_THREAD_ID`), `clock_gettime()` as the clocksource |
| CPU | a host thread (`host/cpu.c`); an IPI is `SIGUSR1` to it, its bits in the CPU's pending word |
| `cpu_local()` | thread-local pointer, read at every call: a task may go on on another CPU's thread |
| TLB shootdown | `smp_call_function_many()`, as x86: each CPU empties its own guest |
| `__switch_to` | the switch of the ISA on kernel stacks: it is not privileged |
| user mode | one host process for each CPU, the guest, which runs each task's code in turn (`guest.c`, `host/guest.c`) |
| guest address space | the guest maps a page of the `memfd` when the task touches it and IR0's tables allow it, as a TLB filled by faults; `tlb_invalidate_*` unmap, a switch of root starts it empty |
| guest system call, fault | SIGSYS (seccomp) and SIGSEGV in the guest; its stub passes the registers through a shared page and a futex, and the entries of the ISA run on the frame they would have had |
| timer during user code | a SIGALRM sent to the guest, that stops it as an interrupt |
| console, disk | a terminal or a socket; a file through the block class |

## Stages

| Stage | Done when |
|-------|-----------|
| H0 | `make hosted` links the generic kernel, which boots to the idle task and panics with a backtrace. No guest. |
| H1 | RAM, heap, timer, console, block file. KTM over a Unix socket next to the serial transport. |
| H2 | The KTM scenarios and kernel tests run without QEMU, those that need a guest report TCONF. A gate, with UBSan; then ASan, which needs marks in `kmalloc` and the page allocator. |
| H3 | Guest processes: address spaces, faults, system calls, signals. Done. |
| H4 | The conformance suite and BusyBox. The same baselines as in QEMU. The suite is done: the x86-64 baseline less 9p and the NIC, which hosted lacks. |
| H5 | Several CPUs, one thread each. Done: the CONFIG_SMP=y kernel passes the suite on four (`ir0-conformance-hosted`, SMP being the default), with ASan too. |

H0 to H2 pay for themselves and risk little. H3 was the hard part. The first
host is x86-64; arm64 follows with its own `guest_<isa>.c`, `stub_<isa>.c`
and `ucontext`, nothing more in `arch/hosted`.

### The guest

A guest is a copy of this program, forked from the kernel, that unmaps
everything but the stub: a few pages of code copied from the section
`ir0_stub` (no libc, no TLS, no calls out of it), the page it shares with the
kernel and its signal stack, all at `0x500000000000`, above IR0's user
addresses. A seccomp filter lets only the stub's code make system calls; any
other is SIGSYS. Every signal of user code runs the stub's handler: it copies
the registers and the vector state (XSAVE) to the shared page, wakes the
kernel and waits on a futex until the kernel gives it registers back, with
the changes of memory to make first.

The kernel builds the frame that `syscall_64.asm` or `isr_stubs_64.asm`
would have on the stack and runs the same C code on it. `switch_to_user_task`
starts the loop again on an empty kernel stack, as an `iretq` leaves it.

What it costs and what it leaves out, for now:

- Each switch of address space starts the guest with no memory: every page
  a task touches after it is one more stop. Tagging the guest by root (one
  guest for each address space, as UML) needs the common TLB code to tell
  the ISA about roots that are not active; it is a later step.
- Each task keeps the XSAVE state up to AVX (what the host's XCR0 gives
  the guest, at most 832 bytes); larger host state (PKRU, AVX-512) is the
  stub's, not the task's.
- User code that jumps into the stub can make system calls of the host. The
  guest is a debugging platform, not a sandbox.
- A host keeps at most `vm.max_map_count` mappings in the guest; past it the
  stub drops them all and the pages fault in again.

With several CPUs a task switch happens in a signal handler of one thread
and the task may go on on another thread: the hosted half keeps its state of
each CPU in arrays indexed by the thread's CPU (`host_cpu_self()`), read at
each access, never a thread-local address kept across a switch. A guest
runs only with interrupts off, so a call into `host/guest.c` stays on one
thread. ASan reserves its allocator at the stub's addresses; the guest
unmaps them first.

What hosted does not show: a missing TLB invalidation is seen only when it
leaves a stale host mapping, a missing barrier only as the host CPU allows
it, and no DMA, cache or firmware bug at all.

## KTM

KTM is the instrument on every platform; hosted adds a link, not a second
KTM:

- done: events carry the monotonic time and the CPU, and are published slot by
  slot, so a reader never takes one half written (`tests/host/test_ktm_ring.py`);
  the flight recorder does the same.
- done: one control protocol. `ktm/control.c` answers the requests of
  `<ir0/ktm/uapi.h>`; `/dev/ktm` brings them from a guest and a registered
  `struct ktm_link` from outside of the machine. The socket of hosted is the
  first link. The `KTM|` lines stay on the console, for the log.

The host tests of the ext2 driver and of the Rust drivers already do this for
one subsystem, each with its own stand-in kernel. With H2 they move onto it.
