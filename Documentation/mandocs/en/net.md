# IR0 Networking Stack

| Field | Value |
|-------|-------|
| Version | 0.3 |
| IR0 phase | T0 |
| Status | stable |
| Depends on | drivers, interrupts, syscalls |
| Man page | IR0-net (section 7) |
| Primary sources | `includes/ir0/netdevice.h`, `net/dev.c`, `drivers/net/net_drivers.c`, `net/net.c`, `net/{core,arp,ipv4,icmp,udp,tcp,dhcp}.rs`, `net/{inet,raw_sock,udp_sock,tcp_sock}.rs`, `rust/kernel/socket.rs`, `net/socket_sys.c`, `net/sock_unix.c`, `drivers/net/rtl8139.c` |

## 1. Overview

IR0 implements an in-kernel IPv4 stack (Ethernet → ARP → IP → ICMP/UDP/TCP), written in Rust,
on NIC drivers that plug into one device class API, `<ir0/netdevice.h>`
(RTL8139, Intel e1000/e1000e and virtio-net on x86-64, BCM2711 GENET on arm64). Programs configure
it with the Linux socket ioctls, and `/proc/net` shows it. The AF_INET sockets are Rust too
(`net/{inet,raw_sock,udp_sock,tcp_sock}.rs`); `rust/kernel/socket.rs` builds
their `struct proto_ops` for `net/socket_sys.c`. A TCP socket drives one
connection of `net/tcp.rs`. Traffic to this host (127/8 and its own address)
is routed to `lo` and goes through the whole stack, as on Linux.

TCP keeps one control block per connection (64 at most), with a 64 KiB send
ring and a 128 KiB receive ring whose free space is the window (scaled,
RFC 7323); segments out of order wait in it. Retransmission is timed (RFC 6298,
200 ms to 120 s) and congestion control is NewReno with fast retransmit. There
is no SACK, timestamps, Nagle or keepalive yet. Wire teardown is honest FIN/ACK
+ guest EOF (`recv` returns 0 after peer FIN and drained RX).

## 2. Internal architecture

| Layer | File | Role |
|-------|------|------|
| Device class | `net/dev.c` | Device list, registration, link state, MTU/MAC changes, poll and IRQ hooks |
| Core (Rust) | `net/core.rs` | `netif_rx` queues a copy on the backlog (1000 frames); the `net_rx` thread or `net_stack_poll()` processes it; Ethernet demux and `net_send` |
| L2 resolve (Rust) | `net/arp.rs` | Neighbour table (64 entries, 5 min); packets wait for the reply, requests retried by `net_rx` (1 s, 3 probes) |
| L3 (Rust) | `net/ipv4.rs` | IPv4 TX/RX, address, routes (16), TX fragmentation; RX fragments dropped; this host's addresses go by `lo` |
| C glue | `net/net.c` | IP protocol list (`ip_deliver_proto`), `ip_output_dev`, `init_net_stack` |
| ICMP (Rust) | `net/icmp.rs` | Echo reply, protocol unreachable; every message also goes to the raw sockets |
| UDP (Rust) | `net/udp.rs` | Checksums, delivery to the sockets or a kernel port handler (DHCP); port unreachable otherwise |
| TCP (Rust) | `net/tcp.rs`, `net/tcp_{input,output,ring}.rs` | Connections, listeners, windows, retransmission, NewReno, TIME_WAIT |
| Socket calls | `net/socket_sys.c` | The syscalls and the file of a socket: user memory, waiting, options, SIGPIPE |
| Families | `net/inet.rs` (`inet_family_ops`), `net/sock_unix.c` | What `socket(2)` makes for a type and protocol |
| Sockets | `net/{tcp_sock,udp_sock,raw_sock}.rs`, `net/sock_unix.c` | One `struct proto_ops` each (`net/sock.h`); the Rust ones through the `Proto` trait of `rust/kernel/socket.rs` |
| Descriptors in flight | `net/scm.c`, `net/stream_buf.c` | `SCM_RIGHTS`, sealed to the bytes they came with |
| DHCP (Rust) | `net/dhcp.rs` | Client; asks for a lease with `ip=dhcp` on the command line |
| NIC drivers | `drivers/net/{rtl8139,bcmgenet}.c`, `drivers/net/e1000.rs`, `drivers/virtio/net.rs` (Rust ones through `net::register`) | Hardware probe, TX/RX rings, `net_device_ops` |
| Driver table | `drivers/net/net_drivers.c` | `net_stack_probe_drivers()` walks the configured `struct net_driver` entries |

Facades: `includes/ir0/netdevice.h` (the NIC class API below) and
`includes/ir0/net.h` (boot, IRQ and poll hooks, and the IPv4 configuration through `ip_get_config()` /
`ip_set_config()`). The other `net/*.h` headers, including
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
| `ndo_get_peer_dev(dev)` | no | the device is not one of a pair (`iflink` is its own index) |

| Call | Owner | Role |
|------|-------|------|
| `alloc_etherdev(priv)`, `netdev_priv()`, `free_netdev()` | driver | Ethernet defaults (MTU 1500, `IFF_BROADCAST`, no IRQ) plus a driver area |
| `register_netdev()`, `unregister_netdev()` | driver | publish or withdraw the device |
| `netif_rx(dev, frame, len)` | driver | hand a received Ethernet frame to the stack |
| `netif_carrier_on/off()` | driver | report the link |
| `dev->stats` | driver + core | packets, bytes, errors, FIFO overruns; the core counts drops and multicast |
| `dev_open()`, `dev_close()`, `dev_change_flags()` | core | `IFF_UP` and `IFF_RUNNING` (up with a carrier) are core state |
| `dev_set_mtu()`, `dev_set_mac_address()` | core | `SIOCSIFMTU` (68..65535), `SIOCSIFHWADDR` |
| `first_net_device()`, `for_each_netdev()`, `dev_get_by_name()`, `dev_get_by_index()` | callers | lookups, newest device first; of a network namespace; `dev_get_by_*()` takes a reference that `dev_put()` drops |

A driver with an interrupt requests it with `irq_request()` and stores the
line in `dev->irq`; one without leaves `irq = -1` and implements
`ndo_poll_controller`. No NIC advertises an offload, so there are no
`NETIF_F_*` feature bits yet: the first driver with checksum offload,
scatter-gather or VLAN adds the bit together with the protocol branch that
uses it.

Virtual interfaces are made by `RTM_NEWLINK` with an `IFLA_INFO_KIND`:
a driver registers its kind with `rtnl_link_register()`
(`includes/ir0/if_link.h`). There is one, `veth` (`drivers/net/veth.c`), a
pair whose link is up while both ends are; `IFLA_NET_NS_PID` and
`IFLA_NET_NS_FD` say the namespace of an end, or move an interface.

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
       → net/raw_sock.rs (CAP_NET_RAW)
       → ipv4::send → arp::output (waits for ARP if needed) → net_send (Ethernet hdr)
       → dev->netdev_ops->ndo_start_xmit
```

**AF_INET stream (client → host):**

```text
  socket/connect/send/recv/close
       → net/tcp_sock.rs → tcp::connect / send / recv / close
       → IP/Ethernet → ndo_start_xmit (lo for this host)
  Peer FIN → tcp::POLL_PEER_FIN → recv returns 0 (EOF)
  Empty RX without FIN → -EAGAIN
```

**AF_INET stream (listen):**

```text
  bind/listen → tcp::listen(port, backlog)
  accept → tcp::accept (SYN → SYN-ACK → ACK → established)
  recv payload → tcp::recv
  peer shutdown(WR) → FIN → ACK → recv EOF (0)
```

**RX:**

```text
  NIC IRQ (irq_dispatch) or ndo_poll_controller (net_stack_poll)
       → netif_rx (copy to the backlog) → net_rx thread → demux EtherType
       → arp::rcv OR ipv4::rcv → icmp / udp / tcp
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
  waits for its event, it answers `-EAGAIN`. `net/tcp_sock.rs` owns the listen/accept/connect
  state; `net/tcp.rs` owns the connection and its segments.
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
- AF_INET stream sockets use `net/tcp.rs`, within the host too (over `lo`).
  What goes to `lo` waits in the backlog: the receive thread, or the next
  receive, poll or connect wait, processes it (never nested in the send). AF_UNIX is `net/sock_unix.c` (see `IR0-ipc`).
- Device/protocol lists assume registration before interrupts enabled (no locks).

## 6. Relations to other subsystems

| Neighbor | Interaction |
|----------|---------------|
| Drivers | `net_stack_probe_drivers()` (bootstrap stage NETWORK) walks the driver table |
| Interrupts | NICs request lines with `irq_request()`; the x86 ISR calls `net_stack_handle_irq()`, which dispatches them and polls IRQ-less devices |
| Syscalls | socket/bind/listen/accept/connect/send/recv → `net/socket_sys.c` |
| netlink | NETLINK_ROUTE (`net/rtnetlink.rs`) and NETLINK_GENERIC with its controller only (`net/genetlink.rs`); both parse through `net/nlmsg.rs`; sockets join multicast groups, and address and route changes are announced to them |
| addresses and routes | Per-interface IPv4 addresses in `net/devinet.rs`; the main routing table (interface, metric, protocol, preferred source) in `net/fib.rs`; C reaches them through `inet_ifa_get/set()` and `ip_route_add/del/walk()` |
| packet sockets | AF_PACKET in Rust (`net/packet.rs`) hears every frame before the stack and ETH_P_ALL sockets hear what it sends; `net/filter.rs` runs their classic BPF (`lib/cbpf.rs`) |
| procfs | `/proc/netinfo`, `/proc/net/{dev,route,pnp,tcp,udp,raw,unix}`; `pnp` gives the DHCP name server in resolv.conf syntax |
| userspace (BusyBox) | `cmd_ping.c`, `cmd_ifconfig.c`, etc. |

## 7. Visual maps

```text
  ┌──────────────┐     ┌──────────┐     ┌─────────┐
  │ socket_sys   │────►│ TCP      │────►│ netdev  │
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
5. x86-64 probes RTL8139, e1000 (`CONFIG_DRV_NIC_E1000`), then virtio-net;
   arm64 probes GENET when `CONFIG_DRV_NIC_BCMGENET=y`, and virtio-net. PCI
   cards without messages share their INTx line (`irq_request()`).
6. A TCP `recv`: drained + peer FIN → 0; drained + no FIN → `-EAGAIN`.
7. `close` of a TCP socket sends FIN after the queued data, or RST with unread data.
8. `IFF_UP` and `IFF_RUNNING` are core state: `SIOCSIFFLAGS` opens or closes
   the device and never sets `IFF_RUNNING`, which means up with a carrier.

## 9. Debugging tips

- Tags: `NET:`, `LOG_*("IP")`, `RTL8139`, `[BOOT]` net IRQ unmask.
- TCP over the NIC: conformance `net_tcp_echo_over_nic`; the stack against a
  fake device: `tests/host/test_rust_drivers.py` (`tests/host/rust_netcore.c`).
- `ip=dhcp`: the lease shows in the log as `DHCP: Lease applied`.
- Build with `CONFIG_ENABLE_NETWORKING=y`; QEMU default NIC (e1000),
  `-device rtl8139`, `-device e1000e` or `-nic user,model=virtio-net-pci`.
- Every card of the machine: conformance `net_every_nic_answers`; e1000 rings,
  errors and link: `tests/host/rust_e1000.c`.

## 10. Future roadmap

- **TCP**: SACK, timestamps, Nagle (`TCP_NODELAY`), keepalive.
- **IPv4 fragment reassembly** — received fragments are dropped.
- **IPv6** — sockets (UDP, TCP), ICMPv6 echo, Neighbor Discovery, SLAAC
  and rtnetlink addresses/routes work (conformance `inet6_*`); missing:
  fragment reassembly, extension headers other than hop-by-hop, DAD, raw
  AF_INET6 sockets, `/proc/net/if_inet6`, `/proc/net/ipv6_route`.
- **Full BSD socket API** (options, OOB, MSG_*) — partial AF_UNIX + AF_INET STREAM.
- e1000: 82540EM, 82545EM and 82574L, proven on QEMU only; no checksum
  offload, jumbo frames, promiscuous mode or multicast filter.
- virtio-net: L3 reach smoke exists (`smoke-nic-reach-virtio`); not default probe for all paths.
- VirtualBox networking/share: **not** a supported product path; use QEMU + 9p.

Legacy: mentioned in `Documentation/DRIVERS.md`, `Documentation/mandocs/en/drivers.md`.
