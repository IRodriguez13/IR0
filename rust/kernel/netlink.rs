// SPDX-License-Identifier: GPL-3.0-only
//! What the netlink protocols need of C (`<ir0/rtnetlink.h>`): the
//! interfaces and addresses rtnetlink describes, and the socket the
//! answers go to. The handlers, net/rtnetlink.rs and net/genetlink.rs, see
//! only safe types: byte slices and plain structs.

use core::ffi::c_void;

use crate::bindings;
use crate::errno::{from_c, Result};

pub type LinkInfo = bindings::rtnl_link_info;
pub type AddrInfo = bindings::rtnl_addr_info;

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

/// The `index`-th interface, in ifindex order.
pub fn link_at(index: u32) -> Option<LinkInfo> {
    let mut out = LinkInfo::default();
    // SAFETY: out is a plain struct C fills.
    (unsafe { bindings::rtnl_link_at(index, &mut out) } == 0).then_some(out)
}

/// The `index`-th IPv4 address.
pub fn addr_at(index: u32) -> Option<AddrInfo> {
    let mut out = AddrInfo::default();
    // SAFETY: out is a plain struct C fills.
    (unsafe { bindings::rtnl_addr_at(index, &mut out) } == 0).then_some(out)
}

type Rcv = fn(&[u8], u32, &mut [u8], &Sink);

/// One request of a netlink socket of C, handed to its protocol's handler.
fn rcv_from_c(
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
    rcv(req, portid, scratch, &Sink(sink));
}

#[allow(unsafe_code)]
#[no_mangle]
pub extern "C" fn rtnetlink_rcv(
    req: *const u8,
    len: usize,
    portid: u32,
    scratch: *mut u8,
    cap: usize,
    sink: *mut c_void,
) {
    rcv_from_c(req, len, portid, scratch, cap, sink, crate::rtnetlink::rcv);
}

#[allow(unsafe_code)]
#[no_mangle]
pub extern "C" fn genetlink_rcv(
    req: *const u8,
    len: usize,
    portid: u32,
    scratch: *mut u8,
    cap: usize,
    sink: *mut c_void,
) {
    rcv_from_c(req, len, portid, scratch, cap, sink, crate::genetlink::rcv);
}
