// SPDX-License-Identifier: GPL-3.0-only
//! Generic netlink (Linux net/netlink/genetlink.c): the controller,
//! nlctrl, through which a NETLINK_GENERIC socket finds the families it
//! can talk to. IR0 registers no other family yet: CTRL_CMD_GETFAMILY of
//! any other name answers ENOENT, as Linux does for a family not loaded.

use crate::errno::{Result, EINVAL, ENOENT, EOPNOTSUPP};
use crate::net::Net;
use crate::netlink::Sink;
use crate::nlmsg::{
    attr_value, name_of, u16_at, Header, Msg, Writer, NLMSG_HDRLEN, NLM_F_DUMP, NLM_F_MULTI,
};

const GENL_HDRLEN: usize = 4;
const GENL_ID_CTRL: u16 = 0x10;
const CTRL_CMD_NEWFAMILY: u8 = 1;
const CTRL_CMD_GETFAMILY: u8 = 3;
const CTRL_ATTR_FAMILY_ID: u16 = 1;
const CTRL_ATTR_FAMILY_NAME: u16 = 2;
const CTRL_ATTR_VERSION: u16 = 3;
const CTRL_ATTR_HDRSIZE: u16 = 4;
const CTRL_ATTR_MAXATTR: u16 = 5;
const CTRL_ATTR_MCAST_GROUPS: u16 = 7;
const CTRL_ATTR_MCAST_GRP_NAME: u16 = 1;
const CTRL_ATTR_MCAST_GRP_ID: u16 = 2;
/// nlctrl as Linux registers it: version 2, attributes up to
/// CTRL_ATTR_OP_POLICY, and its "notify" group, numbered as the family.
const CTRL_NAME: &[u8] = b"nlctrl";
const CTRL_VERSION: u8 = 2;
const CTRL_ATTR_MAX: u32 = 10;
const CTRL_NOTIFY_NAME: &[u8] = b"notify\0";
const CTRL_NOTIFY_ID: u32 = GENL_ID_CTRL as u32;

/// CTRL_CMD_NEWFAMILY for nlctrl (Linux ctrl_fill_info()).
fn ctrl_family(m: &mut Msg<'_>) -> Option<()> {
    // struct genlmsghdr
    m.put(&[CTRL_CMD_NEWFAMILY, CTRL_VERSION, 0, 0])?;
    let mut name = [0u8; 7];
    name[..CTRL_NAME.len()].copy_from_slice(CTRL_NAME);
    m.attr(CTRL_ATTR_FAMILY_NAME, &name)?;
    m.attr(CTRL_ATTR_FAMILY_ID, &GENL_ID_CTRL.to_ne_bytes())?;
    m.attr(CTRL_ATTR_VERSION, &u32::from(CTRL_VERSION).to_ne_bytes())?;
    m.attr(CTRL_ATTR_HDRSIZE, &0u32.to_ne_bytes())?;
    m.attr(CTRL_ATTR_MAXATTR, &CTRL_ATTR_MAX.to_ne_bytes())?;
    m.nest(CTRL_ATTR_MCAST_GROUPS, |m| {
        m.nest(1, |m| {
            m.attr(CTRL_ATTR_MCAST_GRP_ID, &CTRL_NOTIFY_ID.to_ne_bytes())?;
            m.attr(CTRL_ATTR_MCAST_GRP_NAME, CTRL_NOTIFY_NAME)
        })
    })
}

/// Linux genl_family_rcv_msg(): a dump needs both NLM_F_ROOT and NLM_F_MATCH.
fn is_dump(h: &Header) -> bool {
    h.flags & NLM_F_DUMP == NLM_F_DUMP
}

fn handle(w: &mut Writer<'_>, msg: &[u8], h: Header) -> Result {
    if h.len < NLMSG_HDRLEN + GENL_HDRLEN {
        return Err(EINVAL);
    }
    // Linux genl_rcv_msg(): a family id nobody registered.
    if h.kind != GENL_ID_CTRL {
        return Err(ENOENT);
    }
    if msg[NLMSG_HDRLEN] != CTRL_CMD_GETFAMILY {
        return Err(EOPNOTSUPP);
    }
    if is_dump(&h) {
        w.message(GENL_ID_CTRL, NLM_F_MULTI, h.seq, &ctrl_family)?;
        return w.done(h.seq);
    }
    // Linux ctrl_getfamily(): by CTRL_ATTR_FAMILY_ID, else by name.
    let attrs = NLMSG_HDRLEN + GENL_HDRLEN;
    let found = if let Some(id) = attr_value(msg, attrs, CTRL_ATTR_FAMILY_ID) {
        u16_at(id, 0) == Some(GENL_ID_CTRL)
    } else if let Some(name) = attr_value(msg, attrs, CTRL_ATTR_FAMILY_NAME) {
        name_of(name) == CTRL_NAME
    } else {
        return Err(EINVAL);
    };
    if !found {
        return Err(ENOENT);
    }
    w.message(GENL_ID_CTRL, 0, h.seq, &ctrl_family)
}

/// Answer every request in `req` from port `portid` into `sink`.
pub(crate) fn rcv(_net: &Net, req: &[u8], portid: u32, scratch: &mut [u8], sink: &Sink) {
    crate::nlmsg::rcv(req, portid, scratch, sink, &handle, is_dump);
}
