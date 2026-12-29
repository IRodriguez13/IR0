// SPDX-License-Identifier: GPL-3.0-only
//! What the inet stack needs of C: the network devices of
//! `<ir0/netdevice.h>`, the registration of a NIC driven from Rust, a heap
//! packet buffer,
//! and the protocols still written in C. net/core.rs, net/arp.rs and
//! net/ipv4.rs see only safe types. IPv4 addresses are `u32` as C keeps
//! ip4_addr_t: network byte order in memory.

use core::cell::UnsafeCell;
use core::ffi::{c_void, CStr};
use core::ops::Deref;
use core::ptr::NonNull;
use core::sync::atomic::{AtomicU64, Ordering};

use crate::bindings;
use crate::errno::{from_c, Result, EINVAL, ENOMEM, EOPNOTSUPP};
use crate::heap::KVec;
use crate::netns::NetState;
use crate::sync::{Guard, Mutex};

pub const ETH_ALEN: usize = 6;
pub const IFNAMSIZ: usize = 16;
/// <ir0/netdevice.h> IFF_UP and IFF_LOOPBACK, the Linux values.
const IFF_UP: u32 = 0x1;
const IFF_LOOPBACK: u32 = 0x8;

/// A network namespace (`<ir0/net_namespace.h>` struct net), with what the
/// inet stack keeps for it (net/netns.rs) one dereference away. A `&Net` is
/// lent by who holds a reference: a socket, a [`NetRef`], or the receive
/// path while frames are processed ([`Draining`]).
#[repr(transparent)]
pub struct Net(UnsafeCell<bindings::net>);

// SAFETY: the C struct changes under rtnl and its own spinlock; the inet
// state is set once, before anyone sees the namespace, and Sync itself.
unsafe impl Sync for Net {}

/// Which namespace something is of: to compare, never to reach it.
#[derive(Clone, Copy, PartialEq, Eq)]
pub struct NetId(usize);

impl NetId {
    /// That of a C caller's namespace.
    pub(super) fn of(net: *const bindings::net) -> Self {
        Self(net as usize)
    }
}

impl Deref for Net {
    type Target = NetState;

    fn deref(&self) -> &NetState {
        // SAFETY: inet_net_init() set it before the namespace was visible,
        // and inet_net_exit() frees it after its last user.
        unsafe { &*(*self.0.get()).inet.cast::<NetState>() }
    }
}

impl Net {
    /// # Safety
    /// `raw` is a live namespace with its inet state for 'a.
    pub(super) unsafe fn from_raw<'a>(raw: *mut bindings::net) -> &'a Net {
        // SAFETY: Net is transparent over the C struct; the caller vouches.
        unsafe { &*raw.cast::<Net>() }
    }

    pub(super) fn raw(&self) -> *mut bindings::net {
        self.0.get()
    }

    /// The caller may change its configuration (CAP_NET_ADMIN).
    pub fn may_admin(&self) -> bool {
        self.capable(bindings::CAP_NET_ADMIN)
    }

    /// The caller may send and hear whole packets in it (CAP_NET_RAW).
    pub fn may_raw(&self) -> bool {
        self.capable(bindings::CAP_NET_RAW)
    }

    /// The caller may take a privileged port of it (CAP_NET_BIND_SERVICE).
    pub fn may_bind_service(&self) -> bool {
        self.capable(bindings::CAP_NET_BIND_SERVICE)
    }

    fn capable(&self, cap: u32) -> bool {
        // SAFETY: reads the current task's credentials; self is live.
        unsafe { bindings::net_capable(self.raw(), cap as core::ffi::c_int) }
    }

    /// The initial namespace.
    pub fn init() -> &'static Net {
        // SAFETY: a static of C, never freed.
        unsafe { Net::from_raw(&raw mut bindings::init_net) }
    }

    /// The caller's namespace.
    pub fn current() -> NetRef {
        // SAFETY: the current task holds its namespace.
        let net = unsafe { Net::from_raw(bindings::current_net()) };
        net.hold()
    }

    /// The namespace of the task the caller calls `pid` (IFLA_NET_NS_PID).
    pub fn by_pid(pid: i32) -> Result<NetRef> {
        let mut net = core::ptr::null_mut();
        // SAFETY: C writes a referenced namespace on success.
        from_c(unsafe { bindings::get_net_ns_by_pid(pid, &mut net) })?;
        NonNull::new(net).map(NetRef).ok_or(EINVAL)
    }

    /// The namespace the caller has open as `fd` (IFLA_NET_NS_FD).
    pub fn by_fd(fd: i32) -> Result<NetRef> {
        let mut net = core::ptr::null_mut();
        // SAFETY: as in by_pid().
        from_c(unsafe { bindings::get_net_ns_by_fd(fd, &mut net) })?;
        NonNull::new(net).map(NetRef).ok_or(EINVAL)
    }

    pub fn is_init(&self) -> bool {
        core::ptr::eq(self, Net::init())
    }

    pub fn id(&self) -> NetId {
        NetId::of(self.raw())
    }

    /// One more reference.
    pub fn hold(&self) -> NetRef {
        // SAFETY: whoever lends &self holds one.
        unsafe { bindings::get_net(self.raw()) };
        // SAFETY: raw() is not null.
        NetRef(unsafe { NonNull::new_unchecked(self.raw()) })
    }

    /// One more reference, unless the last one is gone already: the
    /// namespace is then ending.
    pub fn try_hold(&self) -> Option<NetRef> {
        // SAFETY: self is there while it is borrowed, whatever its count.
        NonNull::new(unsafe { bindings::maybe_get_net(self.raw()) }).map(NetRef)
    }

    /// Its lo; None while the namespace is being made or ends.
    pub fn loopback(&self) -> Option<Dev<'_>> {
        // SAFETY: lo lives as long as the namespace; the pointer is set
        // before any task is in it.
        let raw = NonNull::new(unsafe { (*self.raw()).loopback_dev })?;
        Some(Dev { raw, net: self })
    }

    fn dev(&self, raw: *mut bindings::net_device) -> Option<DevRef<'_>> {
        NonNull::new(raw).map(|raw| DevRef { hold: DevHold(raw), net: self })
    }

    /// Its device called `name` (SO_BINDTODEVICE), if there is one.
    pub fn dev_by_name(&self, name: &[u8]) -> Option<DevRef<'_>> {
        let mut buf = [0u8; IFNAMSIZ];
        let n = name.iter().position(|&c| c == 0).unwrap_or(name.len());
        if n >= buf.len() {
            return None;
        }
        buf[..n].copy_from_slice(&name[..n]);
        // SAFETY: buf is NUL-terminated; the device comes referenced.
        self.dev(unsafe { bindings::dev_get_by_name(self.raw(), buf.as_ptr().cast()) })
    }

    /// Its device with interface index `ifindex`, if there is one.
    pub fn dev_by_index(&self, ifindex: i32) -> Option<DevRef<'_>> {
        // SAFETY: the device comes referenced.
        self.dev(unsafe { bindings::dev_get_by_index(self.raw(), ifindex) })
    }

    /// The device for a destination off this host (ip_output_dev()).
    pub fn output_dev(&self) -> Option<DevRef<'_>> {
        // SAFETY: the device comes referenced.
        self.dev(unsafe { bindings::ip_output_dev(self.raw()) })
    }
}

/// A reference to a namespace.
pub struct NetRef(NonNull<bindings::net>);

// SAFETY: the count is atomic, and Net is Sync.
unsafe impl Send for NetRef {}
// SAFETY: as for Send.
unsafe impl Sync for NetRef {}

impl Deref for NetRef {
    type Target = Net;

    fn deref(&self) -> &Net {
        // SAFETY: referenced while this lives.
        unsafe { Net::from_raw(self.0.as_ptr()) }
    }
}

impl Clone for NetRef {
    fn clone(&self) -> Self {
        self.hold()
    }
}

impl Drop for NetRef {
    fn drop(&mut self) {
        // SAFETY: the reference this owned.
        unsafe { bindings::put_net(self.0.as_ptr()) }
    }
}

/// Every namespace with its inet state: who holds the lock processes the
/// received frames, and no device changes its namespace meanwhile.
static NETS: Mutex<Nets> = Mutex::new(Nets { list: KVec::new(), ticked: 0 });

struct Nets {
    list: KVec<NetPtr>,
    /// The uptime (ms) of the last round of timers.
    ticked: u32,
}

struct NetPtr(*mut bindings::net);

// SAFETY: only dereferenced with NETS locked, which keeps it there.
unsafe impl Send for NetPtr {}

/// The receive path's turn (Linux's softirq on one queue): held while a task
/// drains, so another waits for it.
pub struct Draining(Guard<'static, Nets>);

impl Draining {
    pub fn begin() -> Self {
        Self(NETS.lock())
    }

    /// Whether this is the first round of timers at `now`, in ms.
    pub fn first_at(&mut self, now: u32) -> bool {
        core::mem::replace(&mut self.0.ticked, now) != now
    }

    /// Every namespace.
    pub fn nets(&self) -> impl Iterator<Item = &Net> {
        // SAFETY: inet_net_exit() takes a namespace off the list, with it
        // locked, before it goes.
        self.0.list.iter().map(|n| unsafe { Net::from_raw(n.0) })
    }

    /// `dev` in the namespace it is in now; None once unregistered.
    pub fn dev<'a>(&'a self, dev: &'a DevHold) -> Option<Dev<'a>> {
        // SAFETY: netdev_set_net() changes it with the list locked, and a
        // namespace has no device left when it goes.
        let net = unsafe { (*dev.0.as_ptr()).net };
        // SAFETY: as above.
        (!net.is_null()).then(|| Dev { raw: dev.0, net: unsafe { Net::from_raw(net) } })
    }
}

/// inet_net_init() of `<net/net_internal.h>`.
#[allow(unsafe_code)]
#[no_mangle]
pub extern "C" fn inet_net_init(net: *mut bindings::net) -> i32 {
    // SAFETY: kmalloc() returns NULL or a block, 16-byte aligned.
    let raw = unsafe { bindings::kmalloc(size_of::<NetState>()) }.cast::<NetState>();
    if raw.is_null() {
        return ENOMEM.to_c();
    }
    // SAFETY: the new block; `net` is the caller's, not yet visible.
    unsafe {
        raw.write(NetState::new());
        (*net).inet = raw.cast();
    }
    if let Err(err) = NETS.lock().list.push(NetPtr(net)) {
        // SAFETY: nobody saw it.
        unsafe { free_state(net) };
        return err.to_c();
    }
    0
}

/// # Safety
/// `net` has the state inet_net_init() made, and no user of it is left.
unsafe fn free_state(net: *mut bindings::net) {
    // SAFETY: as the caller says.
    unsafe {
        let raw = (*net).inet.cast::<NetState>();
        (*net).inet = core::ptr::null_mut();
        raw.drop_in_place();
        bindings::ir0_rust_kfree(raw.cast());
    }
}

/// inet_net_exit() of `<net/net_internal.h>`: no socket and no device is
/// left in `net`.
#[allow(unsafe_code)]
#[no_mangle]
pub extern "C" fn inet_net_exit(net: *mut bindings::net) {
    let mut nets = NETS.lock();
    if let Some(i) = nets.list.iter().position(|n| n.0 == net) {
        nets.list.remove(i);
    }
    for other in nets.list.iter() {
        // SAFETY: on the list, which is locked.
        crate::netns::forget_peer(unsafe { Net::from_raw(other.0) }, NetId::of(net));
    }
    crate::netns::exit(NetId::of(net));
    // SAFETY: off the list, without devices, sockets nor connections.
    unsafe { free_state(net) };
}

/// peernet2id() of `<ir0/net_namespace.h>`.
#[allow(unsafe_code)]
#[no_mangle]
pub extern "C" fn peernet2id(net: *mut bindings::net, peer: *mut bindings::net) -> i32 {
    crate::netns::id_of_peer(net_arg(&net), NetId::of(peer)).map_or_else(|e| e.to_c(), |i| i as i32)
}

/// netdev_set_net() of `<net/net_internal.h>`.
#[allow(unsafe_code)]
#[no_mangle]
pub extern "C" fn netdev_set_net(dev: *mut bindings::net_device, net: *mut bindings::net) {
    let _turn = NETS.lock();
    // SAFETY: a device of the caller, under rtnl and the receive turn.
    unsafe { (*dev).net = net };
}

/// inetdev_destroy() of `<net/net_internal.h>`.
#[allow(unsafe_code)]
#[no_mangle]
pub extern "C" fn inetdev_destroy(dev: *mut bindings::net_device) {
    if let Some(dev) = dev_arg(&dev) {
        crate::netns::dev_down_for_good(dev);
    }
}

/// net_rx_kick() of `<net/net_internal.h>`.
#[no_mangle]
pub extern "C" fn net_rx_kick() {
    crate::net_core::kick();
}

/// Free the namespaces whose last reference went. Task context, no lock.
pub fn cleanup_namespaces() {
    // SAFETY: as documented above.
    unsafe { bindings::cleanup_net() }
}

/// A device that is kept: in a queue or a table. It may leave its namespace
/// meanwhile; [`Draining::dev`] says where it is.
pub struct DevHold(NonNull<bindings::net_device>);

// SAFETY: the count is atomic; the fields have their own locks or are
// counters read as hints, as in C.
unsafe impl Send for DevHold {}
// SAFETY: as for Send.
unsafe impl Sync for DevHold {}

impl DevHold {
    pub fn is(&self, dev: Dev<'_>) -> bool {
        self.0 == dev.raw
    }
}

impl Drop for DevHold {
    fn drop(&mut self) {
        // SAFETY: the reference this owned.
        unsafe { bindings::dev_put(self.0.as_ptr()) }
    }
}

/// A device looked up in a namespace, with a reference.
pub struct DevRef<'n> {
    hold: DevHold,
    net: &'n Net,
}

impl<'n> DevRef<'n> {
    pub fn get(&self) -> Dev<'_> {
        Dev { raw: self.hold.0, net: self.net }
    }

    /// Move it to `net`, named after `pat` if its name is taken there (Linux
    /// dev_change_net_namespace()). RTNL held.
    pub fn moved_to<'m>(self, net: &'m Net, pat: Option<&[u8]>) -> Result<DevRef<'m>> {
        let pat = pat.map(c_ifname).transpose()?;
        let raw = pat.as_ref().map_or(core::ptr::null(), |p| p.as_ptr());
        // SAFETY: a registered device and a live namespace; pat is
        // NUL-terminated or NULL.
        from_c(unsafe {
            bindings::dev_change_net_namespace(self.hold.0.as_ptr(), net.raw(), raw.cast())
        })?;
        Ok(DevRef { hold: self.hold, net })
    }
}

/// `name` for C, NUL-terminated.
pub fn c_ifname(name: &[u8]) -> Result<[u8; IFNAMSIZ]> {
    let mut buf = [0u8; IFNAMSIZ];
    let room = buf.get_mut(..name.len()).filter(|b| b.len() < IFNAMSIZ).ok_or(EINVAL)?;
    room.copy_from_slice(name);
    Ok(buf)
}

/// A device of the namespace it is used in: a referenced one, lent.
#[derive(Clone, Copy)]
pub struct Dev<'a> {
    raw: NonNull<bindings::net_device>,
    net: &'a Net,
}

impl PartialEq for Dev<'_> {
    fn eq(&self, o: &Self) -> bool {
        self.raw == o.raw
    }
}

impl<'a> Dev<'a> {
    pub(super) fn raw(&self) -> *mut bindings::net_device {
        self.raw.as_ptr()
    }

    /// The namespace it was found in.
    pub fn net(&self) -> &'a Net {
        self.net
    }

    pub fn hold(&self) -> DevHold {
        // SAFETY: whoever lends it holds a reference.
        unsafe { bindings::dev_hold(self.raw()) };
        DevHold(self.raw)
    }

    /// It, with a reference of its own.
    pub fn get_ref(&self) -> DevRef<'a> {
        DevRef { hold: self.hold(), net: self.net }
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
        let mut out = [0u8; IFNAMSIZ];
        // SAFETY: a registered device has a NUL-terminated name that lives
        // as long as it.
        let name = unsafe { CStr::from_ptr((*self.raw()).name) }.to_bytes();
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

    /// Linux dev_change_name(). RTNL held.
    pub fn set_name(&self, name: &[u8]) -> Result {
        let name = c_ifname(name)?;
        // SAFETY: as in change_flags(); the name is NUL-terminated.
        from_c(unsafe { bindings::dev_change_name(self.raw(), name.as_ptr().cast()) })
    }

    /// Linux dev_set_mac_address(). RTNL held.
    pub fn set_mac(&self, mac: &[u8; ETH_ALEN]) -> Result {
        // SAFETY: as in change_flags().
        from_c(unsafe { bindings::dev_set_mac_address(self.raw(), mac.as_ptr()) })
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

    /// lo sent `len` bytes and so received them. Several CPUs send by it at
    /// once.
    pub fn count_looped(&self, len: usize) {
        // SAFETY: a registered device; everybody adds to these four of lo
        // here, atomically.
        let add = |field: *mut u64, n: u64| unsafe { AtomicU64::from_ptr(field) }.fetch_add(n, Ordering::Relaxed);
        // SAFETY: as above.
        let stats = unsafe { &raw mut (*self.raw()).stats };
        // SAFETY: the fields of a live struct.
        let (tx, tx_bytes, rx, rx_bytes) = unsafe {
            (&raw mut (*stats).tx_packets, &raw mut (*stats).tx_bytes, &raw mut (*stats).rx_packets, &raw mut (*stats).rx_bytes)
        };
        add(tx, 1);
        add(tx_bytes, len as u64);
        add(rx, 1);
        add(rx_bytes, len as u64);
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

/// A card driven from Rust, as register() gave it to its driver, which never
/// goes: the handle may be kept and sent anywhere.
#[derive(Clone, Copy, PartialEq, Eq)]
pub struct NetDev(NonNull<bindings::net_device>);

// SAFETY: the C device outlives its driver; the counters are hints, as in C.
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

    /// A frame the card received, to the stack (Linux netif_rx()); any
    /// context, the stack copies it.
    pub fn rx(&self, frame: &[u8]) {
        // SAFETY: a registered device; the counters are hints, as in C.
        unsafe {
            (*self.raw()).stats.rx_packets += 1;
            (*self.raw()).stats.rx_bytes += frame.len() as u64;
        }
        netif_rx(self.raw(), frame.as_ptr().cast(), frame.len());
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

    /// `frames` that the card dropped: no receive buffer was free.
    pub fn count_rx_overrun(&self, frames: u32) {
        // SAFETY: as in rx().
        unsafe {
            (*self.raw()).stats.rx_errors += u64::from(frames);
            (*self.raw()).stats.rx_fifo_errors += u64::from(frames);
        }
    }

    /// The card has a link or lost it (Linux netif_carrier_on(), _off()).
    pub fn set_carrier(&self, up: bool) {
        // SAFETY: a registered device; any context.
        unsafe {
            if up {
                bindings::netif_carrier_on(self.raw())
            } else {
                bindings::netif_carrier_off(self.raw())
            }
        }
    }
}

/// A network card driven from Rust (Linux struct net_device_ops). The stack
/// calls `xmit` under the device's transmit lock, one frame at a time, and
/// `poll` when it waits for frames and the card may have some. `open` and
/// `stop` start and quiesce the card as the interface goes up and down, in
/// task context under RTNL; a card without them runs from its probe on.
/// `set_mac` gives it a new station address.
pub trait Driver: Sync + 'static {
    fn xmit(&self, dev: NetDev, frame: &[u8]) -> Result;
    fn poll(&self, _dev: NetDev) {}
    fn open(&self, _dev: NetDev) -> Result {
        Ok(())
    }
    fn stop(&self, _dev: NetDev) {}
    fn set_mac(&self, _dev: NetDev, _mac: [u8; ETH_ALEN]) -> Result {
        Err(EOPNOTSUPP)
    }
}

/// A row of a platform's NIC table (drivers/net/net_drivers.h).
#[repr(transparent)]
pub struct NetDriver(bindings::net_driver);

// SAFETY: a name and a function, both constant.
unsafe impl Sync for NetDriver {}

impl NetDriver {
    pub const fn new(name: &'static CStr, probe: extern "C" fn() -> i32) -> Self {
        Self(bindings::net_driver { name: name.as_ptr(), probe: Some(probe) })
    }
}

/// `net_driver!(e1000_driver, c"e1000", probe);`: the one symbol a NIC
/// driver exports, for the platform's table. `probe` finds its cards.
#[allow(unused_macros)]
macro_rules! net_driver {
    ($symbol:ident, $name:literal, $probe:path) => {
        #[allow(unsafe_code, non_upper_case_globals)]
        #[no_mangle]
        pub static $symbol: $crate::net::NetDriver = {
            extern "C" fn entry() -> i32 {
                $crate::errno::to_c($probe())
            }
            $crate::net::NetDriver::new($name, entry)
        };
    };
}

/// The C operations of a `T`, one table for every card of that type.
struct Ops<T>(core::marker::PhantomData<T>);

impl<T: Driver> Ops<T> {
    const TABLE: bindings::net_device_ops = bindings::net_device_ops {
        ndo_open: Some(ndo_open::<T>),
        ndo_stop: Some(ndo_stop::<T>),
        ndo_start_xmit: Some(ndo_start_xmit::<T>),
        ndo_set_mac_address: Some(ndo_set_mac_address::<T>),
        ndo_poll_controller: Some(ndo_poll_controller::<T>),
        ndo_get_peer_dev: None,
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

unsafe extern "C" fn ndo_open<T: Driver>(dev: *mut bindings::net_device) -> i32 {
    let Some(nd) = NonNull::new(dev).map(NetDev) else {
        return EINVAL.to_c();
    };
    // SAFETY: dev is a device register::<T>() made.
    crate::errno::to_c(unsafe { driver_of::<T>(dev) }.open(nd))
}

unsafe extern "C" fn ndo_stop<T: Driver>(dev: *mut bindings::net_device) -> i32 {
    if let Some(nd) = NonNull::new(dev).map(NetDev) {
        // SAFETY: dev is a device register::<T>() made.
        unsafe { driver_of::<T>(dev) }.stop(nd);
    }
    0
}

unsafe extern "C" fn ndo_set_mac_address<T: Driver>(
    dev: *mut bindings::net_device,
    addr: *const u8,
) -> i32 {
    let Some(nd) = NonNull::new(dev).map(NetDev) else {
        return EINVAL.to_c();
    };
    // SAFETY: dev is a device register::<T>() made; the core passes an
    // address of ETH_ALEN bytes and holds RTNL, which guards dev_addr.
    unsafe {
        let mac = addr.cast::<[u8; ETH_ALEN]>().read();
        let done = driver_of::<T>(dev).set_mac(nd, mac);
        if done.is_ok() {
            (*dev).dev_addr = mac;
        }
        crate::errno::to_c(done)
    }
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
    /// Its transport checksum is not computed (Linux CHECKSUM_PARTIAL):
    /// where the segment starts, and where in it the field is, which holds
    /// the sum of the pseudo-header. Who sends it by a card fills it in; lo
    /// hands it over as it is, and nobody checks it.
    partial: Option<(u16, u16)>,
}

// SAFETY: the buffer is plain heap memory owned by this value alone.
unsafe impl Send for PacketBuf {}

impl PacketBuf {
    /// `len` zeroed bytes. kmalloc() also serves interrupt context.
    pub fn zeroed(len: usize) -> Result<Self> {
        // An empty datagram is one too, and kmalloc(0) is NULL.
        // SAFETY: kmalloc() returns NULL or len zeroed bytes.
        let ptr = unsafe { bindings::kmalloc(len.max(1)) }.cast::<u8>();
        NonNull::new(ptr).map(|ptr| Self { ptr, len, partial: None }).ok_or(ENOMEM)
    }

    pub fn copy_from(data: &[u8]) -> Result<Self> {
        let mut buf = Self::zeroed(data.len())?;
        buf.as_mut_slice().copy_from_slice(data);
        Ok(buf)
    }

    /// See the field.
    pub fn partial(&self) -> Option<(u16, u16)> {
        self.partial
    }

    pub fn set_partial(&mut self, partial: Option<(u16, u16)>) {
        self.partial = partial;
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
pub fn deliver_ip(dev: Dev, proto: u8, payload: &[u8], src: u32, dst: u32, ttl: u8) -> Result {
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

/// Look at the cards without an interrupt line and run the stack
/// (net_stack_poll()); whether there are any: what they receive comes only
/// from here, so a socket waiter looks again every tick (POLL_BUSY_LOOP)
/// instead of sleeping until its Waker. What comes by the other devices
/// needs nobody to look. Task context, no lock held.
pub fn poll_devices() -> bool {
    // SAFETY: reads the device list.
    let polled = unsafe { bindings::net_stack_needs_poll() };
    if polled {
        // SAFETY: as the caller says.
        unsafe { bindings::net_stack_poll() }
    }
    polled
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
    let Some(raw) = NonNull::new(dev) else {
        return;
    };
    // SAFETY: the driver owns len bytes at frame for the call.
    let frame = unsafe { slice_or_empty(frame, len) };
    // SAFETY: the driver's device, which it holds.
    unsafe { bindings::dev_hold(raw.as_ptr()) };
    if !crate::net_core::rx(DevHold(raw), frame) {
        // SAFETY: as above; a lost increment is harmless.
        unsafe { (*raw.as_ptr()).stats.rx_dropped += 1 };
    }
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
    let Some(dev) = dev_arg(&dev) else {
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
    crate::errno::to_c(PacketBuf::copy_from(payload).and_then(|p| crate::net_core::send(dev, ethertype, dest, p)))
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

/// The device of a C caller that keeps it in its namespace for the call
/// (rtnl, or the receive path); None when it is in none.
fn dev_arg(dev: &*mut bindings::net_device) -> Option<Dev<'_>> {
    let raw = NonNull::new(*dev)?;
    // SAFETY: as documented above.
    let net = unsafe { (*raw.as_ptr()).net };
    // SAFETY: a namespace outlives the devices in it.
    (!net.is_null()).then(|| Dev { raw, net: unsafe { Net::from_raw(net) } })
}

/// The namespace of a C caller that holds it for the call.
fn net_arg(net: &*mut bindings::net) -> &Net {
    // SAFETY: as documented above.
    unsafe { Net::from_raw(*net) }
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
    let Some(dev) = dev_arg(&dev) else {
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
pub extern "C" fn ip_route_add(net: *mut bindings::net, r: *const bindings::ip_route_info) -> i32 {
    if r.is_null() {
        return EINVAL.to_c();
    }
    // SAFETY: the caller owns the struct for the call.
    let r = route_from_c(unsafe { &*r });
    crate::errno::to_c(crate::fib::insert(net_arg(&net), r, crate::fib::Insert::Exclusive))
}

/// SIOCDELRT: the route of that prefix whose given fields match.
#[allow(unsafe_code)]
#[no_mangle]
pub extern "C" fn ip_route_del(net: *mut bindings::net, r: *const bindings::ip_route_info) -> i32 {
    if r.is_null() {
        return EINVAL.to_c();
    }
    // SAFETY: as in ip_route_add().
    let raw = unsafe { &*r };
    let mut want = route_from_c(raw);
    want.protocol = 0;
    crate::errno::to_c(crate::fib::delete(net_arg(&net), &want, raw.metric != 0).map(|_| ()))
}

/// Each route, in the order they were added, until `cb` returns non-zero
/// (then -1).
#[allow(unsafe_code)]
#[no_mangle]
pub extern "C" fn ip_route_walk(
    net: *mut bindings::net,
    cb: Option<unsafe extern "C" fn(*const bindings::ip_route_info, *mut c_void) -> i32>,
    ctx: *mut c_void,
) -> i32 {
    let Some(cb) = cb else {
        return EINVAL.to_c();
    };
    let mut ret = 0;
    crate::fib::each(net_arg(&net), |r| {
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
    net: *mut bindings::net,
    cb: Option<unsafe extern "C" fn(*const bindings::inet6_ifaddr_info, *mut c_void) -> i32>,
    ctx: *mut c_void,
) -> i32 {
    let Some(cb) = cb else {
        return EINVAL.to_c();
    };
    let mut ret = 0;
    crate::addrconf::each(net_arg(&net), |a| {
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
    net: *mut bindings::net,
    cb: Option<unsafe extern "C" fn(*const bindings::ip6_route_info, *mut c_void) -> i32>,
    ctx: *mut c_void,
) -> i32 {
    let Some(cb) = cb else {
        return EINVAL.to_c();
    };
    let mut ret = 0;
    crate::ipv6::each_route(net_arg(&net), |r| {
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
    let (Some(dev), Some(out)) = (dev_arg(&dev), NonNull::new(out)) else {
        return EINVAL.to_c();
    };
    let Some(a) = crate::devinet::primary(dev) else {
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
    let Some(dev) = dev_arg(&dev) else {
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
    let Some(dev) = dev_arg(&dev) else {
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
