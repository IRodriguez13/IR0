// SPDX-License-Identifier: GPL-3.0-only
//! What the inet stack needs of C: the network devices of
//! `<ir0/netdevice.h>` (the NIC drivers stay in C), a heap packet buffer,
//! and the protocols still written in C. net/core.rs, net/arp.rs and
//! net/ipv4.rs see only safe types. IPv4 addresses are `u32` as C keeps
//! ip4_addr_t: network byte order in memory.

use core::ffi::c_void;
use core::ptr::NonNull;

use crate::bindings;
use crate::errno::{from_c, Result, EINVAL, ENOMEM};

pub const ETH_ALEN: usize = 6;
/// <ir0/netdevice.h> IFF_LOOPBACK, the Linux value.
const IFF_LOOPBACK: u32 = 0x8;

/// A registered network device. Devices are registered once and never
/// freed while the stack runs, so a handle may be kept and sent anywhere.
#[derive(Clone, Copy, PartialEq, Eq)]
pub struct NetDev(NonNull<bindings::net_device>);

// SAFETY: the C device outlives the stack; its fields have their own locks
// or are counters read as hints, as in C.
unsafe impl Send for NetDev {}
// SAFETY: as for Send.
unsafe impl Sync for NetDev {}

impl NetDev {
    fn raw(&self) -> *mut bindings::net_device {
        self.0.as_ptr()
    }

    pub fn mac(&self) -> [u8; ETH_ALEN] {
        // SAFETY: a registered device; the address changes only under rtnl.
        unsafe { (*self.raw()).dev_addr }
    }

    pub fn is_loopback(&self) -> bool {
        // SAFETY: as in mac().
        unsafe { (*self.raw()).flags & IFF_LOOPBACK != 0 }
    }

    pub fn mtu(&self) -> usize {
        // SAFETY: as in mac().
        unsafe { (*self.raw()).mtu as usize }
    }

    /// One frame to the driver, under its transmit lock.
    pub fn xmit(&self, frame: &[u8]) -> Result {
        // SAFETY: a registered device; frame is valid for its length and the
        // driver copies it before returning.
        from_c(unsafe {
            bindings::netif_start_xmit(self.raw(), frame.as_ptr().cast(), frame.len())
        })
    }

    /// The counters are hints, bumped without a lock as C does.
    pub fn count_rx_dropped(&self) {
        // SAFETY: a registered device; a lost increment is harmless.
        unsafe { (*self.raw()).stats.rx_dropped += 1 }
    }

    pub fn count_multicast(&self) {
        // SAFETY: as in count_rx_dropped().
        unsafe { (*self.raw()).stats.multicast += 1 }
    }
}

/// A frame or packet on the kernel heap, owned by whoever holds it.
pub struct PacketBuf {
    ptr: NonNull<u8>,
    len: usize,
}

// SAFETY: the buffer is plain heap memory owned by this value alone.
unsafe impl Send for PacketBuf {}

impl PacketBuf {
    /// `len` zeroed bytes. kmalloc() also serves interrupt context.
    pub fn zeroed(len: usize) -> Result<Self> {
        if len == 0 {
            return Err(EINVAL);
        }
        // SAFETY: kmalloc() returns NULL or len zeroed bytes.
        let ptr = unsafe { bindings::kmalloc(len) }.cast::<u8>();
        NonNull::new(ptr).map(|ptr| Self { ptr, len }).ok_or(ENOMEM)
    }

    pub fn copy_from(data: &[u8]) -> Result<Self> {
        let mut buf = Self::zeroed(data.len())?;
        buf.as_mut_slice().copy_from_slice(data);
        Ok(buf)
    }

    pub fn as_slice(&self) -> &[u8] {
        // SAFETY: ptr owns len initialized bytes.
        unsafe { core::slice::from_raw_parts(self.ptr.as_ptr(), self.len) }
    }

    pub fn as_mut_slice(&mut self) -> &mut [u8] {
        // SAFETY: as in as_slice(), borrowed mutably.
        unsafe { core::slice::from_raw_parts_mut(self.ptr.as_ptr(), self.len) }
    }
}

impl Drop for PacketBuf {
    fn drop(&mut self) {
        // SAFETY: ptr came from kmalloc() and is freed once.
        unsafe { bindings::ir0_rust_kfree(self.ptr.as_ptr().cast()) }
    }
}

/// Hand an IPv4 payload to the protocol of `proto` that is still in C
/// (ICMP, UDP, TCP). Err(ENOPROTOOPT): no such protocol.
pub fn deliver_ip(dev: NetDev, proto: u8, payload: &[u8], src: u32, dst: u32, ttl: u8) -> Result {
    // SAFETY: a registered device; payload is valid for the call and the
    // C handler copies what it keeps.
    from_c(unsafe {
        bindings::ip_deliver_proto(
            dev.raw(),
            proto,
            payload.as_ptr().cast(),
            payload.len(),
            src,
            dst,
            ttl,
        )
    })
}

/// The device for a destination off this host (net.c ip_output_dev()).
pub fn output_dev() -> Option<NetDev> {
    // SAFETY: reads the device list; devices are never freed.
    NonNull::new(unsafe { bindings::ip_output_dev() }).map(NetDev)
}

/// An ICMP message to the raw ICMP sockets still in C (net/sock_raw.c).
pub fn raw_deliver(src: u32, dst: u32, ttl: u8, msg: &[u8]) {
    // SAFETY: msg is valid for the call; C copies what it queues.
    unsafe { bindings::raw_sock_deliver(src, dst, ttl, msg.as_ptr().cast(), msg.len()) }
}

/// A UDP datagram to the sockets still in C (net/sock_udp.c); false when
/// no socket has its port.
pub fn sock_udp_deliver(src: u32, sport: u16, dport: u16, data: &[u8]) -> bool {
    // SAFETY: data is valid for the call; C copies what it queues.
    unsafe { bindings::udp_sock_deliver(src, sport, dport, data.as_ptr().cast(), data.len()) != 0 }
}

/// The C type of a kernel UDP port handler (DHCP).
pub type UdpHandlerFn =
    unsafe extern "C" fn(*mut bindings::net_device, u32, u16, *const c_void, usize, *mut c_void);

/// A kernel UDP port handler and its argument, as C registered them.
#[derive(Clone, Copy)]
pub struct UdpHandler {
    f: UdpHandlerFn,
    arg: *mut c_void,
}

// SAFETY: C registers handlers that may run in the net_rx thread; arg is
// theirs and only passed back.
unsafe impl Send for UdpHandler {}

impl UdpHandler {
    pub fn call(&self, dev: NetDev, src: u32, sport: u16, data: &[u8]) {
        // SAFETY: a handler C registered for this; data lives for the call.
        unsafe { (self.f)(dev.raw(), src, sport, data.as_ptr().cast(), data.len(), self.arg) }
    }
}

#[allow(unsafe_code)]
#[no_mangle]
pub extern "C" fn udp_register_handler(port: u16, f: Option<UdpHandlerFn>, arg: *mut c_void) {
    if let Some(f) = f {
        let _ = crate::udp::register(port, UdpHandler { f, arg });
    }
}

#[allow(unsafe_code)]
#[no_mangle]
pub extern "C" fn udp_send(
    dev: *mut bindings::net_device,
    dst: u32,
    sport: u16,
    dport: u16,
    data: *const c_void,
    len: usize,
) -> i32 {
    let Some(dev) = NonNull::new(dev).map(NetDev) else {
        return EINVAL.to_c();
    };
    if data.is_null() && len != 0 {
        return EINVAL.to_c();
    }
    // SAFETY: the caller owns len bytes at data for the call.
    let data = unsafe { slice_or_empty(data, len) };
    crate::errno::to_c(crate::udp::send(dev, dst, sport, dport, data))
}

/// C callers zero the checksum field first; the result goes in as is.
#[allow(unsafe_code)]
#[no_mangle]
pub extern "C" fn udp_checksum(data: *const c_void, len: usize, src: u32, dst: u32) -> u16 {
    // SAFETY: the caller owns len bytes at data for the call.
    let data = unsafe { slice_or_empty(data, len) };
    crate::udp::checksum(data, src, dst).to_be()
}

/// # Safety
/// `p` is null with `len` 0, or valid for `len` bytes for the call.
unsafe fn slice_or_empty<'a>(p: *const c_void, len: usize) -> &'a [u8] {
    if p.is_null() {
        &[]
    } else {
        // SAFETY: as the caller promises.
        unsafe { core::slice::from_raw_parts(p.cast::<u8>(), len) }
    }
}

#[allow(unsafe_code)]
#[no_mangle]
pub extern "C" fn netif_rx(dev: *mut bindings::net_device, frame: *const c_void, len: usize) {
    let Some(dev) = NonNull::new(dev).map(NetDev) else {
        return;
    };
    if frame.is_null() {
        dev.count_rx_dropped();
        return;
    }
    // SAFETY: the driver owns len bytes at frame for the call.
    let frame = unsafe { core::slice::from_raw_parts(frame.cast::<u8>(), len) };
    crate::net_core::rx(dev, frame);
}

#[allow(unsafe_code)]
#[no_mangle]
pub extern "C" fn net_send(
    dev: *mut bindings::net_device,
    ethertype: u16,
    dest: *const u8,
    payload: *const c_void,
    len: usize,
) -> i32 {
    let Some(dev) = NonNull::new(dev).map(NetDev) else {
        return EINVAL.to_c();
    };
    if dest.is_null() || payload.is_null() {
        return EINVAL.to_c();
    }
    // SAFETY: the caller owns ETH_ALEN bytes at dest and len at payload.
    let (dest, payload) = unsafe {
        (
            &*dest.cast::<[u8; ETH_ALEN]>(),
            core::slice::from_raw_parts(payload.cast::<u8>(), len),
        )
    };
    crate::errno::to_c(crate::net_core::send(dev, ethertype, dest, payload))
}

#[no_mangle]
pub extern "C" fn net_rx_drain() {
    let _ = crate::net_core::run();
}

/// The net_rx kernel thread (net.c spawns it): processes what interrupts
/// queued, as Linux's softirq / ksoftirqd.
#[no_mangle]
pub extern "C" fn net_rx_thread() {
    crate::net_core::thread();
}

/// The device of a C caller, or None.
fn dev_arg(dev: *mut bindings::net_device) -> Option<NetDev> {
    NonNull::new(dev).map(NetDev)
}

#[allow(unsafe_code)]
#[no_mangle]
pub extern "C" fn ip_send_ttl(
    dev: *mut bindings::net_device,
    dest: u32,
    proto: u8,
    payload: *const c_void,
    len: usize,
    ttl: u8,
) -> i32 {
    let Some(dev) = dev_arg(dev) else {
        return EINVAL.to_c();
    };
    if payload.is_null() {
        return EINVAL.to_c();
    }
    // SAFETY: the caller owns len bytes at payload for the call.
    let payload = unsafe { core::slice::from_raw_parts(payload.cast::<u8>(), len) };
    crate::errno::to_c(crate::ipv4::send(dev, dest, proto, payload, ttl))
}

#[no_mangle]
pub extern "C" fn ip_send(
    dev: *mut bindings::net_device,
    dest: u32,
    proto: u8,
    payload: *const c_void,
    len: usize,
) -> i32 {
    ip_send_ttl(dev, dest, proto, payload, len, 0)
}

/// The Internet checksum of len bytes, ready to store (network order).
#[allow(unsafe_code)]
#[no_mangle]
pub extern "C" fn ip_checksum(data: *const c_void, len: usize) -> u16 {
    if data.is_null() {
        return 0;
    }
    // SAFETY: the caller owns len bytes at data for the call.
    let data = unsafe { core::slice::from_raw_parts(data.cast::<u8>(), len) };
    crate::ipv4::checksum(data).to_be()
}

#[no_mangle]
pub extern "C" fn ip_next_hop(dest: u32) -> u32 {
    crate::ipv4::next_hop(dest)
}

#[no_mangle]
pub extern "C" fn ip_route_add(dest: u32, mask: u32, gateway: u32) -> i32 {
    crate::errno::to_c(crate::ipv4::route_add(dest, mask, gateway))
}

#[no_mangle]
pub extern "C" fn ip_route_del(dest: u32, mask: u32) -> i32 {
    crate::errno::to_c(crate::ipv4::route_del(dest, mask))
}

#[no_mangle]
pub extern "C" fn ip_routes_seed_from_globals() -> i32 {
    crate::errno::to_c(crate::ipv4::routes_seed())
}

/// Each route, newest first, until `cb` returns non-zero (then -1).
#[no_mangle]
pub extern "C" fn ip_route_walk(
    cb: Option<extern "C" fn(u32, u32, u32, *mut c_void) -> i32>,
    ctx: *mut c_void,
) -> i32 {
    let Some(cb) = cb else {
        return EINVAL.to_c();
    };
    let mut ret = 0;
    crate::ipv4::routes_each(|r| {
        if ret == 0 && cb(r.dest, r.mask, r.gateway, ctx) != 0 {
            ret = -1;
        }
    });
    ret
}

#[allow(unsafe_code)]
#[no_mangle]
pub extern "C" fn ip_get_config(cfg: *mut bindings::ip_config) {
    let Some(cfg) = NonNull::new(cfg) else {
        return;
    };
    let c = crate::ipv4::config();
    // SAFETY: the caller owns the struct.
    unsafe {
        cfg.as_ptr().write(bindings::ip_config {
            addr: c.addr,
            netmask: c.netmask,
            gateway: c.gateway,
        })
    };
}

#[allow(unsafe_code)]
#[no_mangle]
pub extern "C" fn ip_set_config(cfg: *const bindings::ip_config) {
    if cfg.is_null() {
        return;
    }
    // SAFETY: the caller owns the struct.
    let c = unsafe { cfg.read() };
    crate::ipv4::set_config(crate::ipv4::Config {
        addr: c.addr,
        netmask: c.netmask,
        gateway: c.gateway,
    });
}

/// The source address of what leaves by `dev` (Linux inet_select_addr()).
#[no_mangle]
pub extern "C" fn inet_select_addr(dev: *mut bindings::net_device) -> u32 {
    dev_arg(dev).map_or(0, crate::ipv4::local_addr)
}

// TCP for net/sock_tcp.c: a connection is an id, >= 0 (net/tcp.h).

#[allow(unsafe_code)]
#[no_mangle]
pub extern "C" fn tcp_pick_ephemeral() -> u16 {
    crate::tcp::pick_ephemeral()
}

#[allow(unsafe_code)]
#[no_mangle]
pub extern "C" fn tcp_conn_connect(raddr: u32, rport: u16, lport: u16) -> i32 {
    crate::tcp::connect(raddr, rport, lport).unwrap_or_else(|e| e.to_c())
}

#[allow(unsafe_code)]
#[no_mangle]
pub extern "C" fn tcp_conn_listen(port: u16, backlog: u32) -> i32 {
    crate::errno::to_c(crate::tcp::listen(port, backlog))
}

#[allow(unsafe_code)]
#[no_mangle]
pub extern "C" fn tcp_conn_unlisten(port: u16) {
    crate::tcp::unlisten(port)
}

#[allow(unsafe_code)]
#[no_mangle]
pub extern "C" fn tcp_conn_accept_pending(port: u16) -> i32 {
    i32::from(crate::tcp::accept_pending(port))
}

#[allow(unsafe_code)]
#[no_mangle]
pub extern "C" fn tcp_conn_accept(
    port: u16,
    raddr: *mut u32,
    rport: *mut u16,
    laddr: *mut u32,
) -> i32 {
    if raddr.is_null() || rport.is_null() || laddr.is_null() {
        return EINVAL.to_c();
    }
    match crate::tcp::accept(port) {
        Ok((id, ra, rp, la)) => {
            // SAFETY: the caller owns the three results.
            unsafe {
                *raddr = ra;
                *rport = rp;
                *laddr = la;
            }
            id
        }
        Err(e) => e.to_c(),
    }
}

#[allow(unsafe_code)]
#[no_mangle]
pub extern "C" fn tcp_conn_send(id: i32, data: *const c_void, len: usize) -> isize {
    if data.is_null() && len != 0 {
        return EINVAL.to_c() as isize;
    }
    // SAFETY: the caller owns len bytes at data for the call.
    let data = unsafe { slice_or_empty(data, len) };
    match crate::tcp::send(id, data) {
        Ok(n) => n as isize,
        Err(e) => e.to_c() as isize,
    }
}

/// Copy out up to len bytes (left in place with peek); with a null buf,
/// drop len bytes. 0: end of the stream.
#[allow(unsafe_code)]
#[no_mangle]
pub extern "C" fn tcp_conn_recv(id: i32, buf: *mut c_void, len: usize, peek: i32) -> isize {
    let out = if buf.is_null() {
        None
    } else {
        // SAFETY: the caller owns len bytes at buf for the call.
        Some(unsafe { core::slice::from_raw_parts_mut(buf.cast::<u8>(), len) })
    };
    match crate::tcp::recv(id, out, len, peek != 0) {
        Ok(n) => n as isize,
        Err(e) => e.to_c() as isize,
    }
}

#[allow(unsafe_code)]
#[no_mangle]
pub extern "C" fn tcp_conn_readable(id: i32) -> i32 {
    i32::try_from(crate::tcp::readable(id)).unwrap_or(i32::MAX)
}

#[allow(unsafe_code)]
#[no_mangle]
pub extern "C" fn tcp_conn_poll(id: i32) -> u32 {
    crate::tcp::poll(id)
}

#[allow(unsafe_code)]
#[no_mangle]
pub extern "C" fn tcp_conn_take_error(id: i32) -> i32 {
    crate::tcp::take_error(id)
}

#[allow(unsafe_code)]
#[no_mangle]
pub extern "C" fn tcp_conn_shutdown(id: i32) -> i32 {
    crate::errno::to_c(crate::tcp::shutdown(id))
}

#[allow(unsafe_code)]
#[no_mangle]
pub extern "C" fn tcp_conn_close(id: i32) {
    crate::tcp::close(id)
}

/// The Linux TCP_* state of the connection for /proc/net/tcp; 7
/// (TCP_CLOSE) for an id that is gone.
#[allow(unsafe_code)]
#[no_mangle]
pub extern "C" fn tcp_conn_state(id: i32) -> u8 {
    crate::tcp::info(id).map_or(7, |i| i.4)
}
