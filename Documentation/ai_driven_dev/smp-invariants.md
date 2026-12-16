# SMP-3 lock inventory

> **Last verified:** 2026-12-08
> **Source of truth:** `kernel/process/registry.c`, `includes/ir0/process.h`, `sched/core.h`, `includes/ir0/spinlock.h`, and the objects below
> **Tree:** `dev` at `ca3df89b` plus P7 (lock-order checker)

Record of the locks that exist in this tree. `ir0_spin_lock_irqsave` masks IRQs (`includes/ir0/spinlock.h`; a `CONFIG_SMP` build hits `#error`) and, with `CONFIG_DEBUG_LOCK_ORDER`, runs the lock-order checker. Each object below names its level of the order (smp-scheduler-design.md D8): 1 registry, 2a/2b/2c subsystem, 3 wait queue, 6 reclaim, 7 heap then pmm.

## current

There is no global. `current` is the `current_task` field of this CPU's `struct ir0_cpu_local` (`includes/ir0/percpu.h`).

`process_set_current()` in `kernel/process/registry.c` is the only writer, through `cpu_local_set_current_task()`. `process_get_current()` in `kernel/process/core.c` is the only reader: `get_current()` from `<asm/current.h>` (each ISA over `includes/asm-generic/current.h`) and `task_to_process()`. `current_process` is a retired name (`scripts/retired_api_names.txt`). `tests/host/host_pmm_stubs.c` defines `process_get_current()` over the host build of `smp/percpu.c`.

## Runqueue lock

`rq_lock(rq)` and `rq_unlock(rq)` live in `sched/core.h`: the spinlock of one CPU's `struct rq`, taken with local IRQs masked. Two rq locks are never held together.

`CONFIG_SCHEDULER` links one policy file (`sched/core.h`, `Makefile`). Policy files never take the lock; `sched/core.c` does. It is held across `switch_to()` and released by the next task in `finish_task_switch()`.

## ir0_spinlock_t objects

29 objects, each defined with `IR0_SPINLOCK_INIT(level)` (arch-guard `[spinlock-level]`). `tcp_lock` is defined in `net/tcp.c` and declared in `net/tcp_internal.h`; that is one object. Every object below is taken with `ir0_spin_lock_irqsave` and dropped with `ir0_spin_unlock_irqrestore`. There is no other acquire.

### fs

- `pipe_lock` (`fs/pipe.c`, 2b) — pipe ids, end counts, and ring state.
- `dcache_lock` (`fs/dcache.c`, 2b) — dentry hash chains, LRU list and count; never held across backend calls, `iput()` or `kmalloc()`.
- `icache_lock` (`fs/inode.c`, 2b) — inode hash chains, `i_count` and `i_state`; never held across backend I/O or with `filemap_lock`.

### ipc

- `ipc_lock` (`ipc/ipc.c`, 3) — channel table, message queues and every `wait_queue_t`: today it is the wait-queue lock.

### mm

- `reclaimer_lock` (`mm/reclaim/reclaim.c`, 6) — reclaimer table. `reclaim_active` is a separate `unsigned long` taken with `test_and_set_bit_lock`, not this type.
- `swap_area_lock` (`mm/swap/swap.c`, 6) — swap-area table (bitmaps, reference counts, in-use counts).
- `heap_lock` (`mm/alloc/allocator.c`, 7) — kernel heap free list and statistics. `kmalloc`, `kcalloc`, and `kfree` reach it through `heap_alloc` / `heap_free`.
- `pmm_lock` (`mm/alloc/pmm.c`, 7, innermost) — frame bitmap, reference counts, and statistics.
- `filemap_lock` (`mm/filemap/filemap.c`, 2b) — the page-cache list and ids; backend I/O runs without it, under the fs-op lock.

### drivers

- `tty_lock` (`drivers/tty/console.c`, 2b) — tty read-waiter table in `tty_sleep_for_input`.
- `input_lock` (`drivers/input/input.c`, 2a) — input device and handler lists, each device's handle list, grab, key/LED/switch state and event delivery. Handlers run under it; a handler's `deferred()` runs after it is dropped.
- `evdev_lock` (`drivers/input/evdev.c`, 2b) — evdev minor table, client lists, grabs, refcounts and client rings. Taken inside `input_lock`, never held across a call into the input core.
- `mousedev_lock` (`drivers/input/mousedev.c`, 2b) — `/dev/input/mice` client queues and the motion gathered since the last report. Taken inside `input_lock`.
- `kbd_lock` (`drivers/tty/vt/keyboard.c`, 2b) — console keyboard modifiers and mode. Taken inside `input_lock`. Translated bytes wait in the flip buffer and reach the line discipline from `kbd_push` (the handler's `deferred()`), with no input lock held, because VINTR/VQUIT signal and `send_signal_pgrp` takes `process_registry` (1).
- `uinput_lock` (`drivers/input/uinput.c`, 2b) — the refcount of each `/dev/uinput` open.
- `keymap_lock` (`drivers/input/keymap.c`, 2c, leaf) — the console keymap, shared by the keyboard IRQ decoder and the ioctls. Taken inside `kbd_lock`; takes nothing.
- `rtl8139_lock` (`drivers/net/rtl8139.c`, 2b) — `rtl8139_rx_processing` in `rtl8139_try_enter_rx` and `rtl8139_leave_rx`.

### net

- `dhcp_lock` (`net/dhcp.c`, 2b) — `dhcp_state` (xid, offer, ack, nak) and the handler-registered flag.
- `udp_sock_lock` (`net/sock_udp.c`, 2b) — every UDP socket: its name, peer and receive queue. `udp_sock_deliver` queues under it, so a socket that `release` took off the list gets no more.
- `raw_sock_lock` (`net/sock_raw.c`, 2b) — the same for the raw ICMP sockets.
- `ip_lock` (`net/ip.c`, 2c, leaf) — the IPv4 configuration, the routes and the packet identifier.
- `arp_lock` (`net/arp.c`, 2b) — ARP cache and per-interface IP list.
- `tcp_lock` (`net/tcp.c`, 2b, extern in `net/tcp_internal.h`) — `tcp_wire_*` connection state. Also taken from `net/tcp_cc.c`, `net/tcp_input.c`, and `net/tcp_listen.c`.
- `udp_lock` (`net/udp.c`, 2b) — UDP port-handler list.
- `icmp_lock` (`net/icmp.c`, 2b) — pending ICMP echo requests and replies.

The socket calls run without the big lock. These mutexes sleep, so no spinlock is held when one is taken:

- `unix_lock` (`net/sock_unix.c`) — every AF_UNIX socket, its name, peer and queues. Held while bytes are copied to user memory; never while a file is dropped, since that may be a socket too.
- `tcp_sock_lock` (`net/sock_tcp.c`) — every AF_INET stream socket. Not held across `tcp_wire_connect`, `_connect_poll`, `_send` or `_close`, which may sleep for the address of the next hop. `tcp_progress_lock`, outside it, lets one task finish a `connect(2)` that did not wait.
- `tcp_connect_lock`, then `tcp_tx_lock` (`net/tcp.c`) — the one outbound connection being made; a segment and the sequence number it uses.
- `rtnl_mutex` (`net/dev.c`, `rtnl_lock()`) — the configuration of the interfaces: the `SIOC*` ioctls and a DHCP lease. Outside `ip_lock` and `arp_lock`.

### kernel/process

- `fork_link_lock` (`kernel/process/fork.c`, 2b) — vfork parent/child table and `fork_pending_child`.
- `process_registry` (`kernel/process/registry_lock.c`, 1) — PID registry and process list, taken only through `process_registry_lock()` / `process_registry_unlock()`. Only the big kernel lock (level 0, not built yet) may be held when it is taken.

### kernel/signals

- `sigqueue_lock` (`kernel/signals/signals.c`, 2b) — every pending set and siginfo list (Linux `sighand->siglock`); senders run in IRQ context too.

### arch/x86-64

- `kstack_slot_lock` (`arch/x86-64/sources/task_stack.c`, 2b) — the kernel-stack slot bitmap.

The `files_struct`, `mm_struct` and `sighand_struct` reference counts are `refcount_t` (`<ir0/refcount.h>`) and take no lock.

## Lock-order checker

With `CONFIG_DEBUG_LOCK_ORDER` (Kconfig, default y) `kernel/locking/spinlock.c` keeps the stack of locks held on this CPU (global on UP, per-CPU with the SMP backend). Taking a lock whose level is not above every held one (a recursive acquisition is the equal case), or a context switch with any lock held (`ir0_spin_assert_none_held()` from `cpu_local_note_context_switch()`), increments `ir0_spin_violations`, prints one `WARNING: lock order violation` report (held levels, addresses, the lock taken and the caller), turns the checker off and lets the kernel run on, as Linux lockdep does; the QEMU runners fail on that line (`LOCK_ORDER_REPORT_RE` in `scripts/ktm_host_safety.py`). A test announces an expected violation in `ir0_spin_expected_violations` to have it only counted (`tests/ktest/test_lock_order.c`, `lock_order_reverse_panics`). The rq lock is not an `ir0_spinlock_t` yet, so the switch exempts nothing.

## Order where one function takes two locks

No function calls `ir0_spin_lock_irqsave` on two different objects in its own body. These are the nests written as a call while a lock is still held.

Two different `ir0_spinlock_t` objects:

- `input_lock` is held while handlers run, so `evdev_lock`, `mousedev_lock` and `kbd_lock` nest inside it.
- `kbd_event` holds `kbd_lock` (under `input_lock`) across `kbd_translate`, which calls `keymap_get_entry`; that takes `keymap_lock`. `keymap_lock` calls nothing that locks, so the reverse never happens.

The outer lock of each nest is level 2a, the inner 2b, and a 2b lock's leaf 2c; the checker rejects the reverse.

No path takes the same object twice, and `pmm_owner_audit` looks owner pids up after dropping `pmm_lock` (stage P6).

`heap_lock` is taken, via `kmalloc` / `kcalloc` / `kfree`, while another lock is still held:

- `ir0_swap_area_install` (`swap_area_lock`): `kmalloc` and `kcalloc`.
- `sched_remove` in `sched/rr.c` and `sched/prio.c` (`rq_lock`): `kfree`.
- `raw_sock_deliver` (`raw_sock_lock`): `kmalloc`, one copy for each socket.
- `arp_lookup_mac` (`arp_lock`): `kfree`. `arp_cache_add` (`arp_lock`): `kfree` in `arp_cache_remove_oldest`; its `kmalloc` runs before the lock, as in `arp_set_interface_ip`.
- `udp_register_handler` allocates before `udp_lock`.
