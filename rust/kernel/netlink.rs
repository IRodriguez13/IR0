// SPDX-License-Identifier: GPL-3.0-only
//! What the netlink protocols need of C (`<ir0/rtnetlink.h>`): the
//! interfaces rtnetlink describes, the sockets the answers and the
//! notifications go to. The handlers, net/rtnetlink.rs and net/genetlink.rs, see
//! only safe types: byte slices and plain structs.

use core::ffi::c_void;

use crate::bindings;
use crate::errno::{from_c, Result, EOPNOTSUPP};
use crate::net::{c_ifname, Dev, DevRef, Net, ETH_ALEN};

const NETLINK_ROUTE: core::ffi::c_int = 0;

pub type LinkInfo = bindings::rtnl_link_info;

/// The socket the answers of one request are queued on.
pub struct Sink(*mut c_void);

impl Sink {
    /// Queue `msg` as one datagram.
    pub fn deliver(&self, msg: &[u8]) -> Result {
        // SAFETY: the sink is the socket C passed to rtnetlink_rcv(), alive
        // and locked for the call; msg is valid for its length.
        from_c(unsafe { bindings::netlink_deliver(self.0, msg.as_ptr(), msg.len()) })
    }
}

/// The `index`-th interface of `net`, in ifindex order.
pub fn link_at(net: &Net, index: u32) -> Option<LinkInfo> {
    let mut out = LinkInfo::default();
    // SAFETY: out is a plain struct C fills.
    (unsafe { bindings::rtnl_link_at(net.raw(), index, &mut out) } == 0).then_some(out)
}

/// Linux rtmsg_ifinfo() of `<ir0/rtnetlink.h>`.
#[allow(unsafe_code)]
#[no_mangle]
pub extern "C" fn rtmsg_ifinfo(kind: core::ffi::c_int, dev: *mut bindings::net_device) {
    let mut link = LinkInfo::default();
    // SAFETY: C passes a device in a namespace, with rtnl held.
    let net = unsafe {
        bindings::rtnl_link_fill(dev, &mut link);
        Net::from_raw((*dev).net)
    };
    crate::rtnetlink::notify_link(net, kind as u16, &link);
}

/// One interface to make, as a request gives it: None for the kind's own.
pub struct LinkConf<'a> {
    pub net: &'a Net,
    pub name: Option<&'a [u8]>,
    pub mac: Option<[u8; ETH_ALEN]>,
    pub mtu: Option<u32>,
    pub ifindex: i32,
    pub flags: u32,
    pub change: u32,
}

impl LinkConf<'_> {
    fn to_c(&self) -> Result<bindings::rtnl_link_conf> {
        let name = c_ifname(self.name.unwrap_or(&[]))?;
        Ok(bindings::rtnl_link_conf {
            net: self.net.raw(),
            name: name.map(|c| c as core::ffi::c_char),
            has_addr: self.mac.is_some(),
            addr: self.mac.unwrap_or_default(),
            mtu: self.mtu.unwrap_or(0),
            ifindex: self.ifindex,
            flags: self.flags,
            change: self.change,
        })
    }
}

/// Make a link of `kind`, `peer` being its other end; EOPNOTSUPP when there
/// is no such kind. RTNL held.
pub fn new_link(kind: &[u8], conf: &LinkConf<'_>, peer: &LinkConf<'_>) -> Result {
    // No kind has a longer name.
    let kind = c_ifname(kind).map_err(|_| EOPNOTSUPP)?;
    let (conf, peer) = (conf.to_c()?, peer.to_c()?);
    // SAFETY: a NUL-terminated name and two plain structs, whose namespaces
    // LinkConf borrows.
    from_c(unsafe { bindings::rtnl_newlink(kind.as_ptr().cast(), &conf, &peer) })
}

/// Take down `dev`, a link new_link() made, and its peer. RTNL held.
pub fn del_link(dev: DevRef<'_>) -> Result {
    // SAFETY: a registered device, which `dev` holds.
    from_c(unsafe { bindings::rtnl_dellink(dev.get().raw()) })
}

/// Tell the listeners of its namespace that `dev` changed. RTNL held.
pub fn link_changed(dev: Dev<'_>) {
    rtmsg_ifinfo(bindings::RTM_NEWLINK as core::ffi::c_int, dev.raw());
}

/// Linux netlink_broadcast() on NETLINK_ROUTE: `msg` to every socket of
/// `net` in `group`.
pub fn broadcast(net: &Net, group: u32, msg: &[u8]) {
    // SAFETY: msg is valid for its length; C copies it for each socket.
    unsafe { bindings::netlink_broadcast(net.raw(), NETLINK_ROUTE, group, msg.as_ptr(), msg.len()) }
}

/// The caller may change the network configuration (CAP_NET_ADMIN).
pub fn capable_net_admin() -> bool {
    // SAFETY: reads the current task's credentials.
    unsafe { bindings::capable(bindings::CAP_NET_ADMIN as core::ffi::c_int) }
}

type Rcv = fn(&Net, &[u8], u32, &mut [u8], &Sink);

/// One request of a netlink socket of C, handed to its protocol's handler.
fn rcv_from_c(
    net: *mut bindings::net,
    req: *const u8,
    len: usize,
    portid: u32,
    scratch: *mut u8,
    cap: usize,
    sink: *mut c_void,
    rcv: Rcv,
) {
    if req.is_null() || scratch.is_null() || sink.is_null() {
        return;
    }
    // SAFETY: af_netlink.c owns len bytes at req and cap at scratch for the
    // call, and holds the socket's lock.
    let (req, scratch) = unsafe {
        (core::slice::from_raw_parts(req, len), core::slice::from_raw_parts_mut(scratch, cap))
    };
    // SAFETY: the socket's namespace, which it holds.
    let net = unsafe { Net::from_raw(net) };
    rcv(net, req, portid, scratch, &Sink(sink));
}

#[allow(unsafe_code)]
#[no_mangle]
pub extern "C" fn rtnetlink_rcv(
    net: *mut bindings::net,
    req: *const u8,
    len: usize,
    portid: u32,
    scratch: *mut u8,
    cap: usize,
    sink: *mut c_void,
) {
    rcv_from_c(net, req, len, portid, scratch, cap, sink, crate::rtnetlink::rcv);
}

#[allow(unsafe_code)]
#[no_mangle]
pub extern "C" fn genetlink_rcv(
    net: *mut bindings::net,
    req: *const u8,
    len: usize,
    portid: u32,
    scratch: *mut u8,
    cap: usize,
    sink: *mut c_void,
) {
    rcv_from_c(net, req, len, portid, scratch, cap, sink, crate::genetlink::rcv);
}
