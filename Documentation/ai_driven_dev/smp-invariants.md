# SMP-3 lock inventory

> **Last verified:** 2026-11-21
> **Source of truth:** `kernel/process/registry.c`, `includes/ir0/process.h`, `sched/core.h`, `includes/ir0/spinlock.h`, and the objects below
> **Tree:** `dev` at `a72f19a8`

Record of the locks that exist in this tree. `ir0_spin_lock_irqsave` masks IRQs and does not touch the lock object (`includes/ir0/spinlock.h`; a `CONFIG_SMP` build hits `#error`). This list is the inventory SMP-3 will turn into an order.

## current

There is no global. `current` is the `current_task` field of this CPU's `struct ir0_cpu_local` (`includes/ir0/percpu.h`).

`process_set_current()` in `kernel/process/registry.c` is the only writer, through `cpu_local_set_current_task()`. `process_get_current()` in `kernel/process/core.c` is the only reader: `get_current()` from `<asm/current.h>` (each ISA over `includes/asm-generic/current.h`) and `task_to_process()`. `current_process` is a retired name (`scripts/retired_api_names.txt`). `tests/host/host_pmm_stubs.c` defines `process_get_current()` over the host build of `smp/percpu.c`.

## Runqueue lock

`rq_lock()` and `rq_unlock()` live in `sched/core.h`. Today they are `irq_save()` and `irq_restore()`. No `ir0_spinlock_t` backs them.

`CONFIG_SCHEDULER` links one policy file (`sched/core.h`, `Makefile`). Policy files never take the lock: `sched/core.c` takes `rq_lock()` in `sched_add`, `sched_remove`, `sched_promote`, `sched_count_runnable`, `init_idle`, `schedule`, `sched_switch_to`, `try_to_wake_up`, `wake_up_new_task`, `resched_curr` and `sched_take_resched`, and calls the policy (`policy_enqueue`, `policy_dequeue`, `policy_promote`, `policy_nr_runnable`, `policy_pick_next`) with it held. The policy queues are fields of `struct rq` and link the `struct sched_entity` embedded in `task_t`, so nothing allocates under the lock (arch-guard check 34). `rq->idle` is never queued; `pick_next_task()` returns it when the policy has nothing.

## ir0_spinlock_t objects

27 objects. `tcp_lock` is defined in `net/tcp.c` and declared in `net/tcp_internal.h`; that is one object. Every object below is taken with `ir0_spin_lock_irqsave` and dropped with `ir0_spin_unlock_irqrestore`. There is no other acquire.

### fs

- `pipe_lock` (`fs/pipe.c`) — pipe ids, end counts, and ring state.
- `named_fifo_lock` (`fs/named_fifo.c`) — in-memory FIFO path table from `mknod`/`mkfifo`.
- `named_devnode_lock` (`fs/named_devnode.c`) — in-memory character and block device nodes from `mknod`.

### ipc

- `ipc_lock` (`ipc/ipc.c`) — channel table and message queues.

### mm

- `reclaimer_lock` (`mm/reclaim/reclaim.c`) — reclaimer table. `reclaim_active` is a separate `unsigned long` taken with `test_and_set_bit_lock`, not this type.
- `swap_area_lock` (`mm/swap/swap.c`) — swap-area table (bitmaps, reference counts, in-use counts).
- `heap_lock` (`mm/alloc/allocator.c`) — kernel heap free list and statistics. `kmalloc`, `kcalloc`, and `kfree` reach it through `heap_alloc` / `heap_free`.
- `pmm_lock` (`mm/alloc/pmm.c`) — frame bitmap, reference counts, and statistics.

### drivers

- `tty_lock` (`drivers/tty/console.c`) — tty read-waiter table in `tty_sleep_for_input`.
- `input_lock` (`drivers/input/input.c`) — input device and handler lists, each device's handle list, grab, key/LED/switch state and event delivery. Handlers run under it.
- `evdev_lock` (`drivers/input/evdev.c`) — evdev minor table, client lists, grabs, refcounts and client rings. Taken inside `input_lock`, never held across a call into the input core.
- `mousedev_lock` (`drivers/input/mousedev.c`) — `/dev/input/mice` client queues and the motion gathered since the last report. Taken inside `input_lock`.
- `kbd_lock` (`drivers/tty/vt/keyboard.c`) — console keyboard modifiers and mode. Taken inside `input_lock`; dropped before bytes reach the line discipline.
- `uinput_lock` (`drivers/input/uinput.c`) — the refcount of each `/dev/uinput` open.
- `rtl8139_lock` (`drivers/net/rtl8139.c`) — `rtl8139_rx_processing` in `rtl8139_try_enter_rx` and `rtl8139_leave_rx`.

### net

- `dhcp_lock` (`net/dhcp.c`) — `dhcp_state` (xid, offer, ack, nak) and the handler-registered flag.
- `sock_udp_lock` (`net/sock_udp.c`) — bound UDP sockets and per-socket RX queues.
- `arp_lock` (`net/arp.c`) — ARP cache and per-interface IP list.
- `tcp_lock` (`net/tcp.c`, extern in `net/tcp_internal.h`) — `tcp_wire_*` connection state. Also taken from `net/tcp_cc.c`, `net/tcp_input.c`, and `net/tcp_listen.c`.
- `udp_lock` (`net/udp.c`) — UDP port-handler list.
- `dns_lock` (`net/dns.c`) — pending DNS queries, the handler-registered flag, and the default server.
- `sock_icmp_lock` (`net/sock_icmp.c`) — open ICMP sockets and per-socket RX queues.
- `icmp_lock` (`net/icmp.c`) — pending ICMP echo requests and replies.

### kernel/process

- `fork_link_lock` (`kernel/process/fork.c`) — vfork parent/child table and `fork_pending_child`.
- `process_registry` (`kernel/process/registry_lock.c`) — PID registry and process list, taken only through `process_registry_lock()` / `process_registry_unlock()`. It is the outermost lock: `ir0_spin_assert_none_held()` counts a caller that already holds another.

The `files_struct`, `mm_struct` and `sighand_struct` reference counts are `refcount_t` (`<ir0/refcount.h>`) and take no lock.

Every object keeps a holder depth: a second acquisition by its holder, or the registry taken under another lock, increments `ir0_spin_violations` (`kernel/locking/spinlock.c`). ktests `tests/ktest/test_lock_order.c` assert it does not move.

## Order where one function takes two locks

No function calls `ir0_spin_lock_irqsave` on two different objects in its own body. These are the nests written as a call while a lock is still held.

Two different `ir0_spinlock_t` objects:

- `named_fifo_create_owned` holds `named_fifo_lock` and calls `pipe_create`, which takes `pipe_lock`.
- `dns_resolve` holds `dns_lock` and calls `udp_register_handler`, which takes `udp_lock`.

No path takes the same object twice, and `pmm_owner_audit` looks owner pids up after dropping `pmm_lock` (stage P6).

`heap_lock` is taken, via `kmalloc` / `kcalloc` / `kfree`, while another lock is still held:

- `named_fifo_create_owned` (`named_fifo_lock`): `pipe_abort_unopened` (`kfree`) and `pipe_create` (`kmalloc`).
- `ir0_swap_area_install` (`swap_area_lock`): `kmalloc` and `kcalloc`.
- `sched_remove` in `sched/rr.c` and `sched/prio.c` (`rq_lock`): `kfree`.
- `sock_udp_rx_enqueue` (`sock_udp_lock`): `kfree`.
- `arp_lookup_mac` (`arp_lock`): `kfree`. `arp_cache_add` (`arp_lock`): `kfree` in `arp_cache_remove_oldest`; its `kmalloc` runs before the lock, as in `arp_set_interface_ip`.
- `udp_unregister_handler` (`udp_lock`): `kfree`. `udp_register_handler` allocates before `udp_lock`, but `dns_resolve` still holds `dns_lock` across that call, so its `kmalloc` runs under `dns_lock`.
