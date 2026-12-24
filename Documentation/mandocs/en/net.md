# IR0 Networking Stack

| Field | Value |
|-------|-------|
| Version | 0.3 |
| IR0 phase | T0 |
| Status | stable |
| Depends on | drivers, interrupts, syscalls |
| Man page | IR0-net (section 7) |
| Primary sources | `includes/ir0/netdevice.h`, `net/dev.c`, `drivers/net/net_drivers.c`, `net/net.c`, `net/tcp.c`, `net/{core,arp,ipv4,icmp,udp}.rs`, `net/dhcp.c`, `net/socket_sys.c`, `net/sock_{inet,tcp,udp,raw,unix}.c`, `drivers/net/rtl8139.c` |

## 1. Overview

IR0 implements an in-kernel IPv4 stack (Ethernet → ARP → IP → ICMP/UDP/TCP wire)
on NIC drivers that plug into one device class API, `<ir0/netdevice.h>`
(RTL8139 and virtio-net on x86-64, BCM2711 GENET on arm64). Programs configure
it with the Linux socket ioctls, and `/proc/net` shows it. In addition, **AF_INET `SOCK_STREAM`** is wired through
`net/sock_tcp.c` onto a minimal **TCP wire** path in `net/tcp.c`
(`tcp_wire_connect` / listen / accept / send / recv / close).

This is **not** a full TCP / Internet stack. Lab paths include limited recovery
(hole rexmit / peer-driven CC smokes — see `smoke-tcp-peer-cc`, `smoke-f8-net`).
There is no production congestion control, no complete out-of-order reassembly,
and no claim of arbitrary Internet reachability. Wire teardown is honest FIN/ACK
+ guest EOF (`recv` returns 0 after peer FIN and drained RX).

## 2. Internal architecture

| Layer | File | Role |
|-------|------|------|
| Device class | `net/dev.c` | Device list, registration, link state, MTU/MAC changes, poll and IRQ hooks |
| Core (Rust) | `net/core.rs` | `netif_rx` queues a copy on the backlog (1000 frames); the `net_rx` thread or `net_stack_poll()` processes it; Ethernet demux and `net_send` |
| L2 resolve (Rust) | `net/arp.rs` | Neighbour table (64 entries, 5 min); packets wait for the reply, requests retried by `net_rx` (1 s, 3 probes) |
| L3 (Rust) | `net/ipv4.rs` | IPv4 TX/RX, address, routes (16), TX fragmentation; RX fragments dropped |
| C glue | `net/net.c` | IP protocol list (`ip_deliver_proto`), `ip_output_dev`, `init_net_stack` |
| ICMP (Rust) | `net/icmp.rs` | Echo reply, protocol unreachable; every message also goes to the raw sockets |
| UDP (Rust) | `net/udp.rs` | Checksums, delivery to the sockets or a kernel port handler (DHCP); port unreachable otherwise |
| TCP wire | `net/tcp.c` | SYN/ACK handshake, payload, FIN/ACK teardown, inbound listeners |
| Socket calls | `net/socket_sys.c` | The syscalls and the file of a socket: user memory, waiting, options, SIGPIPE |
| Families | `net/sock_inet.c`, `net/sock_unix.c` | What `socket(2)` makes for a type and protocol |
| Sockets | `net/sock_{tcp,udp,raw,unix}.c` | One `struct proto_ops` each (`net/sock.h`); TCP uses `tcp_wire_*` |
| Descriptors in flight | `net/scm.c`, `net/stream_buf.c` | `SCM_RIGHTS`, sealed to the bytes they came with |
| DHCP | `net/dhcp.c` | Client; asks for a lease with `ip=dhcp` on the command line |
| NIC drivers | `drivers/net/{rtl8139,virtio_net,bcmgenet}.c` | Hardware probe, TX/RX rings, `net_device_ops` |
| Driver table | `drivers/net/net_drivers.c` | `net_stack_probe_drivers()` walks the configured `struct net_driver` entries |

Facades: `includes/ir0/netdevice.h` (the NIC class API below) and
`includes/ir0/net.h` (boot, IRQ and poll hooks, and the IPv4 configuration through `ip_get_config()` /
`ip_set_config()`) and `net/tcp.h`. The other `net/*.h` headers, including
`net/net_internal.h` (protocol registration and `net_send`), are private to
`net/`. When `CONFIG_ENABLE_NETWORKING=0`, `net/net_compat.c` provides weak
stubs for the hooks called from outside the stack.

### NIC class API

Every NIC is one `struct net_device` (name, `dev_addr`, `flags`, `mtu`, `irq`,
link `state`, one `struct net_device_stats`) with a
`const struct net_device_ops *netdev_ops`. Protocols, socket ioctls and the
pseudo filesystems use only this API; no driver exports a function.

| Op | Required | When NULL |
|----|----------|-----------|
| `ndo_start_xmit(dev, frame, len)` | yes | `register_netdev()` returns `-EINVAL` |
| `ndo_open(dev)` / `ndo_stop(dev)` | no | `dev_open()` / `dev_close()` only change the flags |
| `ndo_set_mac_address(dev, addr)` | no | `dev_set_mac_address()` returns `-EOPNOTSUPP`; `eth_mac_addr()` serves cards that filter nothing by address |
| `ndo_poll_controller(dev)` | no | `net_stack_poll()` skips the card |

| Call | Owner | Role |
|------|-------|------|
| `alloc_etherdev(priv)`, `netdev_priv()`, `free_netdev()` | driver | Ethernet defaults (MTU 1500, `IFF_BROADCAST`, no IRQ) plus a driver area |
| `register_netdev()`, `unregister_netdev()` | driver | publish or withdraw the device |
| `netif_rx(dev, frame, len)` | driver | hand a received Ethernet frame to the stack |
| `netif_carrier_on/off()` | driver | report the link |
| `dev->stats` | driver + core | packets, bytes, errors, FIFO overruns; the core counts drops and multicast |
| `dev_open()`, `dev_close()`, `dev_change_flags()` | core | `IFF_UP` and `IFF_RUNNING` (up with a carrier) are core state |
| `dev_set_mtu()`, `dev_set_mac_address()` | core | `SIOCSIFMTU` (68..65535), `SIOCSIFHWADDR` |
| `first_net_device()`, `for_each_netdev()`, `dev_get_by_name()` | callers | lookups, newest device first |

A driver with an interrupt requests it with `irq_request()` and stores the
line in `dev->irq`; one without leaves `irq = -1` and implements
`ndo_poll_controller`. No NIC advertises an offload, so there are no
`NETIF_F_*` feature bits yet: the first driver with checksum offload,
scatter-gather or VLAN adds the bit together with the protocol branch that
uses it.

## 3. Data flow

**Boot (networking enabled):**

```text
  init_all_drivers → init_net_stack()
       → net_stack_probe_drivers(): each net_driver probe
         → alloc_etherdev + register_netdev (+ irq_request)
       → dev_open() on every registered device
       → arp_init → ip_init → icmp_init → udp_init
       → ip_init sets static IPv4 (QEMU user: 10.0.2.15/24, gw 10.0.2.2)
  init loaded → ip_auto_config(): with ip=dhcp, a task asks for a lease
```

**TX (ping example):**

```text
  sendto() on a SOCK_RAW IPPROTO_ICMP socket
       → net/sock_raw.c (CAP_NET_RAW)
       → ip_send → arp::output (waits for ARP if needed) → net_send (Ethernet hdr)
       → dev->netdev_ops->ndo_start_xmit
```

**AF_INET stream (client → host):**

```text
  socket/connect/send/recv/close
       → net/sock_tcp.c → tcp_wire_connect / send / recv / close
       → IP/Ethernet → ndo_start_xmit
  Peer FIN → inbound.peer_fin → tcp_wire_recv returns 0 (EOF)
  Empty RX without FIN → -EAGAIN
```

**AF_INET stream (listen):**

```text
  bind/listen → tcp_wire_listen_register(port)
  accept → tcp_wire_accept_take (SYN → SYN-ACK → taken inbound)
  recv payload → tcp_wire_recv
  peer shutdown(WR) → FIN → ACK → recv EOF (0)
```

**RX:**

```text
  NIC IRQ (irq_dispatch) or ndo_poll_controller (net_stack_poll)
       → netif_rx (copy to the backlog) → net_rx thread → demux EtherType
       → ARP handler OR ip_receive → ICMP/UDP/TCP wire handlers
```

**Idle:** the idle task (`sched/idle.c`) calls `net_stack_poll()`, which runs every device's `ndo_poll_controller`. DHCP waits poll the NIC and sleep `clock_sleep()` between polls; ARP does not wait.

ASCII:

```text
  app ──► socket_sys ──► proto_ops ─► TCP/ICMP/UDP ──► IP ──► ARP ──► net_send
                                                                    │
  NIC IRQ / poll ◄──────────────────────────────── ndo_start_xmit ◄┘
       │
       └──► netif_rx ──► protocol handlers
```

## 4. Responsibilities

- Drivers fill a `net_device` and its `net_device_ops`, report the carrier and
  count into `dev->stats`; the core owns the device list, `IFF_UP`/`IFF_RUNNING`
  and the answers for missing ops.
- `netif_rx` only queues; the core demultiplexes to ARP and IPv4, and the IP protocols still in C register handlers that `ip_deliver_proto` calls.
- `net/socket_sys.c` copies user memory and sleeps; an op of `struct proto_ops` never
  waits for its event, it answers `-EAGAIN`. `sock_tcp.c` owns the listen/accept/connect
  state; `tcp_wire_*` owns segments.
- userspace (BusyBox) (`ping`, `ifconfig`, `route`, `netstat`) use syscalls only.

### Adding a NIC

1. Write `drivers/net/<card>.c` with a static probe that finds the hardware,
   `alloc_etherdev()`s the device, fills `name`, `dev_addr` and
   `netdev_ops`, calls `netif_carrier_on/off()`, `register_netdev()`, and
   `irq_request()` for its line (or implements `ndo_poll_controller`).
2. Implement `ndo_start_xmit`; leave every op the card lacks NULL. Count
   packets, bytes and errors in `dev->stats`; hand received frames to
   `netif_rx()`.
3. Export one `const struct net_driver <card>_driver` (declared in
   `drivers/net/net_drivers.h`) and list it in `drivers/net/net_drivers.c`
   under its Kconfig symbol; add the object and the symbol to the `Makefile`
   and `setup/Kconfig`.
4. Nothing outside `drivers/net/` changes: no public header, no call from
   `net/`, `fs/` or `kernel/`.

## 5. Subsystem boundaries

- `net/` uses `includes/ir0/*`; no direct `#include <drivers/...>` from portable trees.
- TCP wire is a **lab** path for smokes and AF_INET STREAM — not BSD sockets parity.
  AF_UNIX is `net/sock_unix.c` (see `IR0-ipc`).
- Device/protocol lists assume registration before interrupts enabled (no locks).

## 6. Relations to other subsystems

| Neighbor | Interaction |
|----------|---------------|
| Drivers | `net_stack_probe_drivers()` (bootstrap stage NETWORK) walks the driver table |
| Interrupts | NICs request lines with `irq_request()`; the x86 ISR calls `net_stack_handle_irq()`, which dispatches them and polls IRQ-less devices |
| Syscalls | socket/bind/listen/accept/connect/send/recv → `net/socket_sys.c` |
| procfs | `/proc/netinfo`, `/proc/net/dev` |
| userspace (BusyBox) | `cmd_ping.c`, `cmd_ifconfig.c`, etc. |

## 7. Visual maps

```text
  ┌──────────────┐     ┌──────────┐     ┌─────────┐
  │ socket_sys   │────►│ TCP wire │────►│ netdev  │
  │ proto_ops    │     │ IP/ICMP  │     │ ops/NIC │
  │ userspace (BusyBox)   │     │ ARP/UDP  │     └─────────┘
  └──────────────┘     └──────────┘
         │                  ▲
         └──── read /proc/net ─ ────┘
```

## 8. Important invariants

1. `net_send` rejects `len > dev->mtu`; frame sanity cap 2000 bytes.
2. No inbound IP fragment reassembly (`IP_RX_REASSEMBLY_SUPPORTED 0`).
3. Multicast non-ARP frames dropped early in `netif_rx`.
4. The kernel answers echo requests and sends none: replies go to raw sockets.
5. x86-64 probes virtio-net, then RTL8139; arm64 probes GENET when
   `CONFIG_DRV_NIC_BCMGENET=y`; E1000 define exists but not wired.
6. `tcp_wire_recv`: drained + `peer_fin` → 0; drained + !fin → `-EAGAIN`.
7. `tcp_wire_close` emits FIN|ACK; peer ACK tracked via `tcp_wire_peer_ack`.
8. `IFF_UP` and `IFF_RUNNING` are core state: `SIOCSIFFLAGS` opens or closes
   the device and never sets `IFF_RUNNING`, which means up with a carrier.

## 9. Debugging tips

- Tags: `NET:`, `LOG_*("IP")`, `RTL8139`, `[BOOT]` net IRQ unmask.
- TCP listen smoke: `F8_TCP_LISTEN_BOUND_OK`, `ACCEPT_OK`, `EOF_OK`, `F8_TCP_LISTEN_OK`.
- TCP client smokes: `smoke-tcp-wire` / `smoke-tcp-guest` (peer hostfwd evidence; battery `smoke-f8-net`).
- Host helpers: `scripts/tcp_wire_host_connector.py`, `scripts/tcp_wire_host_listener.py`.
- `ip=dhcp`: the lease shows in the log as `DHCP: Lease applied`.
- Build with `CONFIG_ENABLE_NETWORKING=y`; QEMU `-device rtl8139`.

## 10. Future roadmap

- **Deeper peer-driven retransmit / RTO / window / congestion** — lab probes exist;
  selftest stubs are not ship gates for “Internet TCP done”.
- **IPv6** — dropped at L2.
- **Full BSD socket API** (options, OOB, MSG_*) — partial AF_UNIX + AF_INET STREAM.
- **Auto DHCP at boot** — static IP until explicit `dhcp` command.
- E1000: **BLOCKED** — no driver MVP (`CONFIG_DRV_NIC_E1000=n`); do not claim.
- virtio-net: L3 reach smoke exists (`smoke-nic-reach-virtio`); not default probe for all paths.
- VirtualBox networking/share: **not** a supported product path; use QEMU + 9p.

Legacy: mentioned in `Documentation/DRIVERS.md`, `Documentation/mandocs/en/drivers.md`.
