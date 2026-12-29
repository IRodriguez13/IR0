# Pila de red de IR0

| Campo | Valor |
|-------|-------|
| Versión | 0.3 |
| Fase IR0 | T0 |
| Estado | stable |
| Depende de | drivers, interrupts, syscalls |
| Página man | IR0-net (sección 7) |
| Fuentes principales | `includes/ir0/netdevice.h`, `net/dev.c`, `drivers/net/net_drivers.c`, `net/net.c`, `net/{core,arp,ipv4,icmp,udp,tcp,dhcp}.rs`, `net/{inet,raw_sock,udp_sock,tcp_sock}.rs`, `rust/kernel/socket.rs`, `net/socket_sys.c`, `net/sock_unix.c`, `drivers/net/rtl8139.c` |

## 1. Visión general

IR0 implementa una pila IPv4 en el kernel (Ethernet → ARP → IP → ICMP/UDP/TCP),
escrita en Rust, sobre drivers de NIC que se conectan a una única API de clase de
dispositivo, `<ir0/netdevice.h>` (RTL8139, Intel e1000/e1000e y virtio-net en
x86-64, BCM2711 GENET en arm64). Los programas la
configuran con los ioctl de socket de Linux, y `/proc/net` la muestra. Los sockets AF_INET también son Rust
(`net/{inet,raw_sock,udp_sock,tcp_sock}.rs`); `rust/kernel/socket.rs` arma su
`struct proto_ops` para `net/socket_sys.c`. Un socket TCP maneja una conexión
de `net/tcp.rs`. El tráfico a este host (127/8 y su propia dirección) se rutea
a `lo` y recorre la pila entera, como en Linux.

TCP tiene un bloque de control por conexión (64 como máximo), con un ring de
envío de 64 KiB y uno de recepción de 128 KiB cuyo espacio libre es la ventana
(escalada, RFC 7323); los segmentos fuera de orden esperan en él. La
retransmisión es por tiempo (RFC 6298, 200 ms a 120 s) y el control de
congestión es NewReno con fast retransmit. Todavía no hay SACK, timestamps,
Nagle ni keepalive. El teardown es FIN/ACK
honesto + EOF en guest (`recv` devuelve 0 tras FIN del peer y RX drenado).

## 2. Arquitectura interna

| Capa | Archivo | Rol |
|------|---------|-----|
| Clase de dispositivo | `net/dev.c` | Lista de dispositivos, registro, estado de enlace, cambios de MTU/MAC, hooks de poll e IRQ |
| Núcleo (Rust) | `net/core.rs` | `netif_rx` encola una copia en el backlog (1000 frames); la procesa el hilo `net_rx` o `net_stack_poll()`; demux Ethernet y `net_send` |
| Resolución L2 (Rust) | `net/arp.rs` | Tabla de vecinos (64 entradas, 5 min); los paquetes esperan la respuesta, `net_rx` reintenta los pedidos (1 s, 3 intentos) |
| L3 (Rust) | `net/ipv4.rs` | TX/RX IPv4, dirección, rutas (16), fragmentación TX; los fragmentos recibidos se descartan |
| Unión con C | `net/net.c` | Lista de protocolos IP (`ip_deliver_proto`), `ip_output_dev`, `init_net_stack` |
| ICMP (Rust) | `net/icmp.rs` | Echo reply, protocolo inalcanzable; todo mensaje va también a los sockets raw |
| UDP (Rust) | `net/udp.rs` | Checksums, entrega a los sockets o a un handler de puerto del kernel (DHCP); si no, puerto inalcanzable |
| TCP (Rust) | `net/tcp.rs`, `net/tcp_{input,output,ring}.rs` | Conexiones, listeners, ventanas, retransmisión, NewReno, TIME_WAIT |
| Llamadas de socket | `net/socket_sys.c` | Las syscalls y el archivo de un socket: memoria de usuario, espera, opciones, SIGPIPE |
| Familias | `net/inet.rs` (`inet_family_ops`), `net/sock_unix.c` | Qué crea `socket(2)` para un tipo y protocolo |
| Sockets | `net/{tcp_sock,udp_sock,raw_sock}.rs`, `net/sock_unix.c` | Un `struct proto_ops` cada uno (`net/sock.h`); los de Rust vía el trait `Proto` de `rust/kernel/socket.rs` |
| Descriptores en vuelo | `net/scm.c`, `net/stream_buf.c` | `SCM_RIGHTS`, unidos a los bytes con los que llegaron |
| DHCP (Rust) | `net/dhcp.rs` | Cliente; pide una concesión con `ip=dhcp` en la línea de comandos |
| Drivers de NIC | `drivers/net/{rtl8139,bcmgenet}.c`, `drivers/net/e1000.rs`, `drivers/virtio/net.rs` (los de Rust vía `net::register`) | Probe del hardware, anillos TX/RX, `net_device_ops` |
| Tabla de drivers | `drivers/net/net_drivers.c` | `net_stack_probe_drivers()` recorre las entradas `struct net_driver` configuradas |

Fachadas: `includes/ir0/netdevice.h` (la API de clase de NIC, abajo) e
`includes/ir0/net.h` (hooks de arranque, IRQ y poll, la configuración IPv4 vía `ip_get_config()` / `ip_set_config()`). Los demás headers `net/*.h`, incluido
`net/net_internal.h` (registro de protocolos y `net_send`), son privados de
`net/`. Con `CONFIG_ENABLE_NETWORKING=0`, `net/net_compat.c` proporciona stubs
débiles para los hooks que se llaman desde fuera del stack.

### API de clase de NIC

Cada NIC es un `struct net_device` (nombre, `dev_addr`, `flags`, `mtu`, `irq`,
`state` de enlace, un `struct net_device_stats`) con un
`const struct net_device_ops *netdev_ops`. Los protocolos, los ioctl de sockets
y los pseudo filesystems usan sólo esta API; ningún driver exporta funciones.

| Op | Obligatoria | Si es NULL |
|----|-------------|------------|
| `ndo_start_xmit(dev, frame, len)` | sí | `register_netdev()` devuelve `-EINVAL` |
| `ndo_open(dev)` / `ndo_stop(dev)` | no | `dev_open()` / `dev_close()` sólo cambian los flags |
| `ndo_set_mac_address(dev, addr)` | no | `dev_set_mac_address()` devuelve `-EOPNOTSUPP`; `eth_mac_addr()` sirve a las placas que no filtran por dirección |
| `ndo_poll_controller(dev)` | no | `net_stack_poll()` saltea la placa |
| `ndo_get_peer_dev(dev)` | no | el dispositivo no es de un par (`iflink` es su propio índice) |

| Llamada | Dueño | Rol |
|---------|-------|-----|
| `alloc_etherdev(priv)`, `netdev_priv()`, `free_netdev()` | driver | valores Ethernet (MTU 1500, `IFF_BROADCAST`, sin IRQ) más un área del driver |
| `register_netdev()`, `unregister_netdev()` | driver | publicar o retirar el dispositivo |
| `netif_rx(dev, frame, len)` | driver | entregar al stack un frame Ethernet recibido |
| `netif_carrier_on/off()` | driver | informar el enlace |
| `dev->stats` | driver + núcleo | paquetes, bytes, errores, desbordes de FIFO; el núcleo cuenta descartes y multicast |
| `dev_open()`, `dev_close()`, `dev_change_flags()` | núcleo | `IFF_UP` e `IFF_RUNNING` (arriba con portadora) son estado del núcleo |
| `dev_set_mtu()`, `dev_set_mac_address()` | núcleo | `SIOCSIFMTU` (68..65535), `SIOCSIFHWADDR` |
| `first_net_device()`, `for_each_netdev()`, `dev_get_by_name()`, `dev_get_by_index()` | llamadores | búsquedas, el dispositivo más nuevo primero; de un network namespace; `dev_get_by_*()` toma una referencia que `dev_put()` suelta |

Un driver con interrupción la pide con `irq_request()` y guarda la línea en
`dev->irq`; uno sin interrupción deja `irq = -1` e implementa
`ndo_poll_controller`. Ninguna NIC anuncia offloads, así que todavía no hay
bits `NETIF_F_*`: el primer driver con offload de checksum, scatter-gather o
VLAN agrega el bit junto con la rama del protocolo que lo usa.

Las interfaces virtuales se crean con `RTM_NEWLINK` y un
`IFLA_INFO_KIND`: un driver registra su tipo con `rtnl_link_register()`
(`includes/ir0/if_link.h`). Hay uno, `veth` (`drivers/net/veth.c`), un par
cuyo enlace está activo mientras lo están ambos extremos;
`IFLA_NET_NS_PID` e `IFLA_NET_NS_FD` dan el namespace de un extremo, o
mueven una interfaz.

## 3. Flujo de datos

**Arranque (red habilitada):**

```text
  init_all_drivers → init_net_stack()
       → net_stack_probe_drivers(): el probe de cada net_driver
         → alloc_etherdev + register_netdev (+ irq_request)
       → dev_open() en cada dispositivo registrado
       → arp_init → ip_init → icmp_init → udp_init
       → ip_init fija IPv4 estática (QEMU user: 10.0.2.15/24, gw 10.0.2.2)
  init cargado → ip_auto_config(): con ip=dhcp, una tarea pide la concesión
```

**TX (ejemplo ping):**

```text
  sendto() en un socket SOCK_RAW IPPROTO_ICMP
       → net/raw_sock.rs (CAP_NET_RAW)
       → ipv4::send → arp::output (espera ARP si hace falta) → net_send (Ethernet hdr)
       → dev->netdev_ops->ndo_start_xmit
```

**AF_INET stream (cliente → host):**

```text
  socket/connect/send/recv/close
       → net/tcp_sock.rs → tcp::connect / send / recv / close
       → IP/Ethernet → ndo_start_xmit (lo para este host)
  FIN del peer → tcp::POLL_PEER_FIN → recv retorna 0 (EOF)
  RX vacío sin FIN → -EAGAIN
```

**AF_INET stream (listen):**

```text
  bind/listen → tcp::listen(port, backlog)
  accept → tcp::accept (SYN → SYN-ACK → ACK → establecida)
  recv payload → tcp::recv
  peer shutdown(WR) → FIN → ACK → recv EOF (0)
```

**RX:**

```text
  IRQ de NIC (irq_dispatch) o ndo_poll_controller (net_stack_poll)
       → netif_rx (copia al backlog) → hilo net_rx → demux EtherType
       → arp::rcv O ipv4::rcv → icmp / udp / tcp
```

**Idle:** la tarea idle (`sched/idle.c`) llama a `net_stack_poll()`, que corre el `ndo_poll_controller` de cada dispositivo.

ASCII:

```text
  app ──► socket_sys ──► proto_ops ─► TCP/ICMP/UDP ──► IP ──► ARP ──► net_send
                                                                    │
  IRQ / poll NIC ◄──────────────────────────────── ndo_start_xmit ◄┘
       │
       └──► netif_rx ──► protocol handlers
```

## 4. Responsabilidades

- Los drivers llenan un `net_device` y sus `net_device_ops`, informan la
  portadora y cuentan en `dev->stats`; el núcleo es dueño de la lista de
  dispositivos, de `IFF_UP`/`IFF_RUNNING` y de las respuestas a las ops ausentes.
- `netif_rx` sólo encola; el núcleo demultiplexa a ARP e IPv4, y los protocolos IP que siguen en C registran handlers que llama `ip_deliver_proto`.
- `net/socket_sys.c` copia memoria de usuario y duerme; una op de `struct proto_ops` nunca
  espera su evento, responde `-EAGAIN`. `net/tcp_sock.rs` posee el estado listen/accept/connect;
  `net/tcp.rs` la conexión y sus segmentos.
- Userspace BusyBox (`ping`, `ifconfig`, `route`, `netstat`) usa solo syscalls.

### Agregar una NIC

1. Escribir `drivers/net/<placa>.c` con un probe estático que encuentre el
   hardware, haga `alloc_etherdev()`, complete `name`, `dev_addr` y
   `netdev_ops`, llame a `netif_carrier_on/off()`, `register_netdev()` e
   `irq_request()` para su línea (o implemente `ndo_poll_controller`).
2. Implementar `ndo_start_xmit`; dejar en NULL toda op que la placa no tenga.
   Contar paquetes, bytes y errores en `dev->stats`; entregar los frames
   recibidos a `netif_rx()`.
3. Exportar un único `const struct net_driver <placa>_driver` (declarado en
   `drivers/net/net_drivers.h`) y listarlo en `drivers/net/net_drivers.c` bajo
   su símbolo Kconfig; agregar el objeto y el símbolo al `Makefile` y a
   `setup/Kconfig`.
4. Nada fuera de `drivers/net/` cambia: ni header público, ni llamadas desde
   `net/`, `fs/` o `kernel/`.

## 5. Límites del subsistema

- `net/` usa `includes/ir0/*`; sin `#include <drivers/...>` directo desde árboles portables.
- Los sockets AF_INET stream usan `net/tcp.rs`, también dentro del host (por `lo`).
  Lo que va a `lo` espera en el backlog: lo procesa el hilo de recepción o el
  próximo receive, poll o espera de connect (nunca anidado en el envío). AF_UNIX es `net/sock_unix.c` (ver `IR0-ipc`).
- Listas device/protocol asumen registro antes de habilitar IRQs (sin locks).

## 6. Relaciones con otros subsistemas

| Vecino | Interacción |
|--------|-------------|
| Drivers | `net_stack_probe_drivers()` (etapa NETWORK del bootstrap) recorre la tabla de drivers |
| Interrupts | Las NIC piden su línea con `irq_request()`; el ISR x86 llama a `net_stack_handle_irq()`, que las despacha y hace poll de los dispositivos sin IRQ |
| Syscalls | socket/bind/listen/accept/connect/send/recv → `net/socket_sys.c` |
| netlink | NETLINK_ROUTE (`net/rtnetlink.rs`) y NETLINK_GENERIC sólo con su controlador (`net/genetlink.rs`); ambos parsean con `net/nlmsg.rs`; los sockets se unen a grupos multicast y reciben los cambios de direcciones y rutas |
| direcciones y rutas | Direcciones IPv4 por interfaz en `net/devinet.rs`; la tabla de rutas principal (interfaz, métrica, protocolo, origen preferido) en `net/fib.rs`; C llega por `inet_ifa_get/set()` e `ip_route_add/del/walk()` |
| packet sockets | AF_PACKET en Rust (`net/packet.rs`) oye cada trama antes que el stack y los sockets ETH_P_ALL oyen lo que envía; `net/filter.rs` ejecuta su BPF clásico (`lib/cbpf.rs`) |
| procfs | `/proc/netinfo`, `/proc/net/{dev,route,pnp,tcp,udp,raw,unix}`; `pnp` da el servidor de nombres del DHCP con la sintaxis de resolv.conf |
| ISD | applets BusyBox / smokes de red |

## 7. Mapas visuales

```text
  ┌──────────────┐     ┌──────────┐     ┌─────────┐
  │ socket_sys   │────►│ TCP      │────►│ netdev  │
  │ proto_ops    │     │ IP/ICMP  │     │ ops/NIC │
  │ userspace    │     │ ARP/UDP  │     └─────────┘
  └──────────────┘     └──────────┘
         │                  ▲
         └──── lectura /proc/net ── ────┘
```

## 8. Invariantes importantes

1. `net_send` rechaza `len > dev->mtu`; tope de sanity 2000 bytes.
2. Sin reensamblado de fragmentos IP inbound (`IP_RX_REASSEMBLY_SUPPORTED 0`).
3. Frames multicast no-ARP se descartan temprano en `netif_rx`.
4. El kernel responde los echo request y no envía ninguno: las respuestas van a los sockets raw.
5. x86-64 hace probe de RTL8139, e1000 (`CONFIG_DRV_NIC_E1000`) y después
   virtio-net; arm64 de GENET con `CONFIG_DRV_NIC_BCMGENET=y`, y virtio-net.
   Las placas PCI sin mensajes comparten su línea INTx (`irq_request()`).
6. Un `recv` TCP: drenado + FIN del peer → 0; drenado sin FIN → `-EAGAIN`.
7. `close` de un socket TCP manda FIN después de lo encolado, o RST si quedó algo sin leer.
8. `IFF_UP` e `IFF_RUNNING` son estado del núcleo: `SIOCSIFFLAGS` abre o
   cierra el dispositivo y nunca fija `IFF_RUNNING`, que significa arriba con
   portadora.

## 9. Consejos de depuración

- Tags: `NET:`, `LOG_*("IP")`, `RTL8139`, `[BOOT]` desenmascarado IRQ red.
- TCP por la NIC: conformance `net_tcp_echo_over_nic`; la pila contra un
  dispositivo falso: `tests/host/test_rust_drivers.py` (`tests/host/rust_netcore.c`).
- `ip=dhcp`: la concesión aparece en el log como `DHCP: Lease applied`.
- Compilar con `CONFIG_ENABLE_NETWORKING=y`; la NIC por defecto de QEMU
  (e1000), `-device rtl8139`, `-device e1000e` o `-nic user,model=virtio-net-pci`.
- Todas las placas de la máquina: conformance `net_every_nic_answers`; anillos,
  errores y enlace de e1000: `tests/host/rust_e1000.c`.

## 10. Roadmap futuro

- **TCP**: SACK, timestamps, Nagle (`TCP_NODELAY`), keepalive.
- **Reensamblado de fragmentos IPv4** — los fragmentos recibidos se descartan.
- **IPv6** — sockets (UDP, TCP), eco ICMPv6, Neighbor Discovery, SLAAC y
  direcciones/rutas por rtnetlink funcionan (conformance `inet6_*`); faltan:
  reensamblado de fragmentos, cabeceras de extensión salvo hop-by-hop, DAD,
  sockets raw AF_INET6, `/proc/net/if_inet6`, `/proc/net/ipv6_route`.
- **API BSD sockets completa** (options, OOB, MSG_*) — AF_UNIX + AF_INET STREAM parcial.
- e1000: 82540EM, 82545EM y 82574L, probado sólo en QEMU; sin offload de
  checksum, tramas jumbo, modo promiscuo ni filtro multicast.
- virtio-net: smoke L3 (`smoke-nic-reach-virtio`); no es el probe por defecto en todos los paths.
- VirtualBox: **no** canónico; usar QEMU + 9p.

Legacy: mencionado en `Documentation/DRIVERS.md`, `Documentation/mandocs/en/drivers.md`.
