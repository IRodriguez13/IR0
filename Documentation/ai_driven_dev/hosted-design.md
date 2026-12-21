# IR0 hosted: the kernel as a Linux process

> **Status:** H0 to H2 done: the kernel tests, plain, with UBSan and with
> ASan, are a gate (`hosted-tests`). x86-64 hosts. H3 on is not decided.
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
build/hosted/ir0 mem=512M disk=root.img root=/dev/vda
gdb -ex 'handle SIGALRM nostop noprint pass' --args build/hosted/ir0
build/hosted/ir0 ktm=/tmp/ir0.sock &
python3 scripts/ktm_link.py /tmp/ir0.sock run mm.vma -- snapshot -- events
make hosted-tests                            # the kernel-tests suite, plain, with UBSan and with ASan
```

`mem=` and `disk=` (up to eight, `/dev/vda` on) are the machine; every other
argument is the command line of the kernel. With `ktm=` the kernel answers that socket
before init, until the client leaves (Linux `kgdbwait`). There are no guests yet: a root
with an init ends in a panic that says so. A panic shows its callers with file
and line (`addr2line`) and ends the program with status 1; power off, with 0.

`HOSTED_SAN=address` or `undefined` after `make PLATFORM=hosted` builds with
that sanitizer. The marks are `<ir0/kasan.h>`: of the heap only what a caller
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
| timer | `timer_create()` to the thread of the CPU, `clock_gettime()` as the clocksource |
| CPU | a host thread; an IPI is a signal to it |
| `cpu_local()` | thread-local pointer |
| `__switch_to` | the switch of the ISA on kernel stacks: it is not privileged |
| guest address space | a host process that shares nothing but the `memfd`. The page tables are still written; `tlb_invalidate_*` applies the difference with `mmap` and `munmap` |
| guest system call, fault | SIGSYS and SIGSEGV in that process, passed on through a shared page and a futex |
| console, disk | a terminal or a socket; a file through the block class |

## Stages

| Stage | Done when |
|-------|-----------|
| H0 | `make hosted` links the generic kernel, which boots to the idle task and panics with a backtrace. No guest. |
| H1 | RAM, heap, timer, console, block file. KTM over a Unix socket next to the serial transport. |
| H2 | The KTM scenarios and kernel tests run without QEMU, those that need a guest report TCONF. A gate, with UBSan; then ASan, which needs marks in `kmalloc` and the page allocator. |
| H3 | Guest processes: address spaces, faults, system calls, signals. |
| H4 | The conformance suite and BusyBox. The same baselines as in QEMU. |
| H5 | Several CPUs, one thread each. |

H0 to H2 pay for themselves and risk little. H3 is the hard part and is
decided again with H2 in hand. The first host is x86-64; arm64 follows with
its own system call entry and `ucontext`, nothing more in `arch/hosted`.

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
