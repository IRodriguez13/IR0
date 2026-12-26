// SPDX-License-Identifier: GPL-3.0-only
//! What the inet stack needs of C: the network devices of
//! `<ir0/netdevice.h>`, the registration of a NIC driven from Rust, a heap
//! packet buffer,
//! and the protocols still written in C. net/core.rs, net/arp.rs and
//! net/ipv4.rs see only safe types. IPv4 addresses are `u32` as C keeps
//! ip4_addr_t: network byte order in memory.

use core::ffi::c_void;
use core::ptr::NonNull;

use crate::bindings;
use crate::errno::{from_c, Result, EINVAL, ENOMEM};

pub const ETH_ALEN: usize = 6;
/// <ir0/netdevice.h> IFF_UP and IFF_LOOPBACK, the Linux values.
const IFF_UP: u32 = 0x1;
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

    /// Its name, NUL-padded.
    pub fn name(&self) -> [u8; 16] {
        let mut out = [0u8; 16];
        // SAFETY: a registered device has a NUL-terminated name that lives
        // as long as it.
        let name = unsafe { core::ffi::CStr::from_ptr((*self.raw()).name) }.to_bytes();
        let n = name.len().min(out.len() - 1);
        out[..n].copy_from_slice(&name[..n]);
        out
    }

    /// Its interface index (register_netdev()).
    pub fn ifindex(&self) -> i32 {
        // SAFETY: as in mac(); set once at registration.
        unsafe { (*self.raw()).ifindex }
    }

    /// IFF_UP: the administrator brought it up.
    pub fn is_up(&self) -> bool {
        // SAFETY: as in mac().
        unsafe { (*self.raw()).flags & IFF_UP != 0 }
    }

    /// Its IFF_* flags.
    pub fn flags(&self) -> u32 {
        // SAFETY: as in mac().
        unsafe { (*self.raw()).flags }
    }

    /// Linux dev_change_flags(): IFF_UP opens or closes it. RTNL held.
    pub fn change_flags(&self, flags: u32) -> Result {
        // SAFETY: a registered device; the core serializes under RTNL.
        from_c(unsafe { bindings::dev_change_flags(self.raw(), flags) })
    }

    /// Linux dev_set_mtu(). RTNL held.
    pub fn set_mtu(&self, mtu: i32) -> Result {
        // SAFETY: as in change_flags().
        from_c(unsafe { bindings::dev_set_mtu(self.raw(), mtu) })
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

impl NetDev {
    /// A frame the card received, to the stack (Linux netif_rx()); any
    /// context, the stack copies it.
    pub fn rx(&self, frame: &[u8]) {
        // SAFETY: a registered device; the counters are hints, as in C.
        unsafe {
            (*self.raw()).stats.rx_packets += 1;
            (*self.raw()).stats.rx_bytes += frame.len() as u64;
        }
        crate::net_core::rx(*self, frame);
    }

    /// A frame the card took to send.
    pub fn count_tx(&self, len: usize) {
        // SAFETY: as in rx().
        unsafe {
            (*self.raw()).stats.tx_packets += 1;
            (*self.raw()).stats.tx_bytes += len as u64;
        }
    }

    pub fn count_tx_error(&self) {
        // SAFETY: as in rx().
        unsafe { (*self.raw()).stats.tx_errors += 1 }
    }

    pub fn count_rx_error(&self) {
        // SAFETY: as in rx().
        unsafe { (*self.raw()).stats.rx_errors += 1 }
    }
}

/// A network card driven from Rust (Linux struct net_device_ops). The stack
/// calls `xmit` under the device's transmit lock, one frame at a time, and
/// `poll` when it waits for frames and the card may have some.
pub trait Driver: Sync + 'static {
    fn xmit(&self, dev: NetDev, frame: &[u8]) -> Result;
    fn poll(&self, _dev: NetDev) {}
}

/// The C operations of a `T`, one table for every card of that type.
struct Ops<T>(core::marker::PhantomData<T>);

impl<T: Driver> Ops<T> {
    const TABLE: bindings::net_device_ops = bindings::net_device_ops {
        ndo_open: None,
        ndo_stop: None,
        ndo_start_xmit: Some(ndo_start_xmit::<T>),
        ndo_set_mac_address: None,
        ndo_poll_controller: Some(ndo_poll_controller::<T>),
    };
}

/// The driver that register() keeps in the device's private area.
///
/// # Safety
///
/// `dev` was registered by register::<T>().
unsafe fn driver_of<T: Driver>(dev: *mut bindings::net_device) -> &'static T {
    // SAFETY: register::<T>() stored a &'static T there before the device
    // was visible.
    unsafe { &**bindings::netdev_priv(dev).cast::<*const T>() }
}

unsafe extern "C" fn ndo_start_xmit<T: Driver>(
    dev: *mut bindings::net_device,
    frame: *const c_void,
    len: usize,
) -> i32 {
    let Some(nd) = NonNull::new(dev).map(NetDev) else {
        return EINVAL.to_c();
    };
    if frame.is_null() {
        return EINVAL.to_c();
    }
    // SAFETY: the stack hands len bytes at frame for the call; dev is ours.
    let (drv, frame) = unsafe {
        (driver_of::<T>(dev), core::slice::from_raw_parts(frame.cast::<u8>(), len))
    };
    crate::errno::to_c(drv.xmit(nd, frame))
}

unsafe extern "C" fn ndo_poll_controller<T: Driver>(dev: *mut bindings::net_device) {
    if let Some(nd) = NonNull::new(dev).map(NetDev) {
        // SAFETY: dev is a device register::<T>() made.
        unsafe { driver_of::<T>(dev) }.poll(nd);
    }
}

/// Make and register the network device of a card (Linux alloc_etherdev()
/// and register_netdev()): named eth<n>, the address `mac`, below `parent`
/// in /sys, carrier on. `irq` is the line whose handler serves the card
/// (Linux dev->irq): the stack then waits for it instead of polling the
/// card every tick; None for a card only `poll` serves.
pub fn register<T: Driver>(
    driver: &'static T,
    mac: [u8; ETH_ALEN],
    parent: Option<crate::device::Device>,
    irq: Option<&crate::irq::Registration>,
) -> Result<NetDev> {
    // SAFETY: a new device, not yet visible to anyone: its fields and its
    // private area (room for one pointer) are ours to fill.
    unsafe {
        let raw = bindings::alloc_etherdev(core::mem::size_of::<*const T>());
        let dev = NonNull::new(raw).ok_or(ENOMEM)?;
        bindings::netdev_priv(raw).cast::<*const T>().write(driver);
        (*raw).dev_addr = mac;
        (*raw).netdev_ops = &Ops::<T>::TABLE;
        if let Some(line) = irq.and_then(|r| i32::try_from(r.irq()).ok()) {
            (*raw).irq = line;
        }
        if let Some(p) = parent {
            (*raw).dev.parent = p.as_raw();
        }
        if let Err(err) = from_c(bindings::register_netdev(raw)) {
            bindings::free_netdev(raw);
            return Err(err);
        }
        bindings::netif_carrier_on(raw);
        Ok(NetDev(dev))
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
        // An empty datagram is one too, and kmalloc(0) is NULL.
        // SAFETY: kmalloc() returns NULL or len zeroed bytes.
        let ptr = unsafe { bindings::kmalloc(len.max(1)) }.cast::<u8>();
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

/// Poll the devices without an interrupt line, then run the stack
/// (net_stack_poll()). Task context.
pub fn poll_devices() {
    // SAFETY: task context, no lock held by the caller.
    unsafe { bindings::net_stack_poll() }
}

/// A device has no interrupt: what it receives comes only from
/// poll_devices(), so a socket waiter looks again every tick
/// (POLL_BUSY_LOOP) instead of sleeping until its Waker.
pub fn devices_polled() -> bool {
    // SAFETY: reads the device list.
    unsafe { bindings::net_stack_needs_poll() }
}

/// rtnl_lock() held: the interface configuration changes as a whole.
pub struct Rtnl(());

impl Rtnl {
    /// Task context.
    pub fn lock() -> Self {
        // SAFETY: a mutex, taken in task context.
        unsafe { bindings::rtnl_lock() };
        Self(())
    }
}

impl Drop for Rtnl {
    fn drop(&mut self) {
        // SAFETY: taken by lock().
        unsafe { bindings::rtnl_unlock() }
    }
}

/// The loopback device (lo), once registered.
pub fn loopback_dev() -> Option<NetDev> {
    // SAFETY: walks the device list; devices are never freed.
    NonNull::new(unsafe { bindings::dev_get_by_name(c"lo".as_ptr()) })
        .map(NetDev)
        .filter(NetDev::is_loopback)
}

/// The device called `name` (SO_BINDTODEVICE), if there is one.
pub fn dev_by_name(name: &[u8]) -> Option<NetDev> {
    let mut buf = [0u8; 16];
    let n = name.iter().position(|&c| c == 0).unwrap_or(name.len());
    if n >= buf.len() {
        return None;
    }
    buf[..n].copy_from_slice(&name[..n]);
    // SAFETY: buf is NUL-terminated; devices are never freed.
    NonNull::new(unsafe { bindings::dev_get_by_name(buf.as_ptr().cast()) }).map(NetDev)
}

/// The device with interface index `ifindex`, if there is one.
pub fn dev_by_index(ifindex: i32) -> Option<NetDev> {
    // SAFETY: walks the device list; devices are never freed.
    NonNull::new(unsafe { bindings::dev_get_by_index(ifindex) }).map(NetDev)
}

/// The device for a destination off this host (net.c ip_output_dev()).
pub fn output_dev() -> Option<NetDev> {
    // SAFETY: reads the device list; devices are never freed.
    NonNull::new(unsafe { bindings::ip_output_dev() }).map(NetDev)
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
    crate::errno::to_c(crate::ipv4::send(dev, 0, dest, proto, payload, crate::ipv4::TxOpt { ttl, ..crate::ipv4::TxOpt::KERNEL }))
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

fn route_from_c(r: &bindings::ip_route_info) -> crate::fib::Route {
    let mut route = crate::fib::simple(
        r.dest,
        crate::devinet::prefixlen(r.mask),
        r.gateway,
        crate::fib::RTPROT_BOOT,
    );
    route.oif = r.ifindex;
    route.metric = r.metric;
    route
}

/// SIOCADDRT and the boot route: EEXIST for one already there.
#[allow(unsafe_code)]
#[no_mangle]
pub extern "C" fn ip_route_add(r: *const bindings::ip_route_info) -> i32 {
    if r.is_null() {
        return EINVAL.to_c();
    }
    // SAFETY: the caller owns the struct for the call.
    let r = route_from_c(unsafe { &*r });
    crate::errno::to_c(crate::fib::insert(r, crate::fib::Insert::Exclusive))
}

/// SIOCDELRT: the route of that prefix whose given fields match.
#[allow(unsafe_code)]
#[no_mangle]
pub extern "C" fn ip_route_del(r: *const bindings::ip_route_info) -> i32 {
    if r.is_null() {
        return EINVAL.to_c();
    }
    // SAFETY: as in ip_route_add().
    let raw = unsafe { &*r };
    let mut want = route_from_c(raw);
    want.protocol = 0;
    crate::errno::to_c(crate::fib::delete(&want, raw.metric != 0).map(|_| ()))
}

/// Each route, in the order they were added, until `cb` returns non-zero
/// (then -1).
#[allow(unsafe_code)]
#[no_mangle]
pub extern "C" fn ip_route_walk(
    cb: Option<unsafe extern "C" fn(*const bindings::ip_route_info, *mut c_void) -> i32>,
    ctx: *mut c_void,
) -> i32 {
    let Some(cb) = cb else {
        return EINVAL.to_c();
    };
    let mut ret = 0;
    crate::fib::each(|r| {
        let row = bindings::ip_route_info {
            dest: r.dest,
            mask: crate::devinet::mask(r.prefixlen),
            gateway: r.gateway,
            ifindex: r.oif,
            metric: r.metric,
        };
        // SAFETY: procfs's callback with its context, on a row that lives
        // for the call.
        if ret == 0 && unsafe { cb(&row, ctx) } != 0 {
            ret = -1;
        }
    });
    ret
}

/// /proc/net/if_inet6: each IPv6 address until `cb` returns non-zero
/// (then -1).
#[allow(unsafe_code)]
#[no_mangle]
pub extern "C" fn inet6_addr_walk(
    cb: Option<unsafe extern "C" fn(*const bindings::inet6_ifaddr_info, *mut c_void) -> i32>,
    ctx: *mut c_void,
) -> i32 {
    let Some(cb) = cb else {
        return EINVAL.to_c();
    };
    let mut ret = 0;
    crate::addrconf::each(|a| {
        let row = bindings::inet6_ifaddr_info {
            addr: a.addr.0,
            ifindex: a.ifindex,
            prefixlen: a.prefixlen,
            scope: crate::addrconf::addr_scope(&a.addr),
            flags: a.flags,
        };
        // SAFETY: procfs's callback with its context, on a row that lives
        // for the call.
        if ret == 0 && unsafe { cb(&row, ctx) } != 0 {
            ret = -1;
        }
    });
    ret
}

/// /proc/net/ipv6_route: each route of the main table until `cb` returns
/// non-zero (then -1).
#[allow(unsafe_code)]
#[no_mangle]
pub extern "C" fn ip6_route_walk(
    cb: Option<unsafe extern "C" fn(*const bindings::ip6_route_info, *mut c_void) -> i32>,
    ctx: *mut c_void,
) -> i32 {
    let Some(cb) = cb else {
        return EINVAL.to_c();
    };
    let mut ret = 0;
    crate::ipv6::each_route(|r| {
        let row = bindings::ip6_route_info {
            dst: r.dst.0,
            gateway: r.gateway.0,
            ifindex: r.oif,
            prefixlen: r.prefixlen,
            metric: r.metric,
            flags: r.rtf_flags(),
        };
        // SAFETY: as in inet6_addr_walk().
        if ret == 0 && unsafe { cb(&row, ctx) } != 0 {
            ret = -1;
        }
    });
    ret
}

/// The primary address of `dev`: 0, or -EADDRNOTAVAIL without one.
#[allow(unsafe_code)]
#[no_mangle]
pub extern "C" fn inet_ifa_get(dev: *mut bindings::net_device, out: *mut bindings::inet_ifa_conf) -> i32 {
    let (Some(dev), Some(out)) = (dev_arg(dev), NonNull::new(out)) else {
        return EINVAL.to_c();
    };
    let Some(a) = crate::devinet::primary(dev.ifindex()) else {
        return crate::errno::EADDRNOTAVAIL.to_c();
    };
    // SAFETY: the caller owns the struct.
    unsafe {
        out.as_ptr().write(bindings::inet_ifa_conf {
            local: a.local,
            netmask: a.mask(),
            broadcast: a.broadcast,
        })
    };
    0
}

/// Linux devinet_ioctl(): the primary address of `dev` replaced.
#[allow(unsafe_code)]
#[no_mangle]
pub extern "C" fn inet_ifa_set(dev: *mut bindings::net_device, conf: *const bindings::inet_ifa_conf) -> i32 {
    let Some(dev) = dev_arg(dev) else {
        return EINVAL.to_c();
    };
    if conf.is_null() {
        return EINVAL.to_c();
    }
    // SAFETY: the caller owns the struct for the call.
    let c = unsafe { conf.read() };
    crate::errno::to_c(crate::devinet::set_primary(dev, c.local, c.netmask, c.broadcast))
}

/// Linux inetdev_event(), addrconf_notify() for NETDEV_UP: lo gets its
/// addresses.
#[no_mangle]
pub extern "C" fn inetdev_up(dev: *mut bindings::net_device) {
    let Some(dev) = dev_arg(dev) else {
        return;
    };
    if dev.is_loopback() {
        crate::devinet::loopback_up(dev);
    }
    crate::addrconf::dev_up(dev);
}

c_show! {
    /// /proc/net/pnp.
    fn ip_pnp_show(out) {
        crate::dhcp::pnp(out).map_err(|_| crate::errno::ENOSPC)
    }
}

/// ip=dhcp, from the task net.c starts: 0 once a lease is applied.
#[allow(unsafe_code)]
#[no_mangle]
pub extern "C" fn dhcp_auto_config() -> i32 {
    crate::errno::to_c(crate::dhcp::auto_config())
}
