// SPDX-License-Identifier: GPL-3.0-only
//! The DHCP client of ip=dhcp (Linux net/ipv4/ipconfig.c, RFC 2131):
//! DISCOVER, OFFER, REQUEST, ACK, from a task, then the lease becomes the
//! address of the interface and the default route.

use core::fmt;

use crate::clock;
use crate::errno::{Result, ENODEV, ETIMEDOUT};
use crate::devinet::{self, IfAddr, IFA_F_PERMANENT, RT_SCOPE_UNIVERSE};
use crate::fib::{self, Insert, RTPROT_BOOT};
use crate::ipv4;
use crate::klog;
use crate::net::{self, Dev, Net, PacketBuf};
use crate::net_core::{self, ETHERTYPE_IP};
use crate::sync::SpinLock;
use crate::udp;

const CLIENT_PORT: u16 = 68;
const SERVER_PORT: u16 = 67;
const BOOTREQUEST: u8 = 1;
const BOOTREPLY: u8 = 2;
const COOKIE: [u8; 4] = [99, 130, 83, 99];
/// The BOOTP fields before the cookie, and the shortest message a server
/// takes (RFC 951 pads to 300).
const BOOTP_LEN: usize = 236;
const MSG_MIN: usize = 300;
const MSG_MAX: usize = 548;
const DISCOVER: u8 = 1;
const OFFER: u8 = 2;
const REQUEST: u8 = 3;
const ACK: u8 = 5;
const NAK: u8 = 6;
const OPT_MASK: u8 = 1;
const OPT_ROUTER: u8 = 3;
const OPT_DNS: u8 = 6;
const OPT_REQUESTED: u8 = 50;
const OPT_LEASE: u8 = 51;
const OPT_TYPE: u8 = 53;
const OPT_SERVER: u8 = 54;
const OPT_PARAMS: u8 = 55;
const OPT_CLIENT_ID: u8 = 61;
const OPT_END: u8 = 255;
const TRIES: usize = 3;
const WAIT_MS: u32 = 3000;
const POLL_MS: u32 = 10;
const RETRY_MS: u32 = 1000;

#[derive(Clone, Copy, Default)]
struct Lease {
    addr: u32,
    mask: u32,
    router: u32,
    dns: u32,
    server: u32,
    secs: u32,
}

#[derive(Clone, Copy)]
enum Reply {
    Offer(Lease),
    Ack(Lease),
    Nak,
}

struct Dhcp {
    xid: u32,
    reply: Option<Reply>,
}

static STATE: SpinLock<Dhcp> = SpinLock::new_inner(Dhcp { xid: 0, reply: None });

/// The lease in use, for /proc/net/pnp.
static APPLIED: SpinLock<Option<Lease>> = SpinLock::new_leaf(None);

/// a.b.c.d of an address in network order.
struct Ip(u32);

impl fmt::Display for Ip {
    fn fmt(&self, f: &mut fmt::Formatter<'_>) -> fmt::Result {
        let b = self.0.to_ne_bytes();
        write!(f, "{}.{}.{}.{}", b[0], b[1], b[2], b[3])
    }
}

/// ip=dhcp: ask for a lease and apply it. Task context; up to ~20 s.
pub fn auto_config() -> Result {
    let r = handshake();
    if let Err(e) = r {
        klog::info(c"DHCP", format_args!("no lease ({}); the static address stays", -e.to_c()));
    }
    r
}

fn handshake() -> Result {
    let dev = Net::init().output_dev().ok_or(ENODEV)?;
    let dev = dev.get();
    udp::register(CLIENT_PORT, rcv)?;
    for _ in 0..TRIES {
        let xid = crate::random::get_u32();
        *STATE.lock() = Dhcp { xid, reply: None };
        // A card that is not ready yet (Linux ic_open_devs() waits too).
        if send(dev, xid, DISCOVER, None).is_err() {
            let _ = clock::sleep_ms(RETRY_MS);
            continue;
        }
        let Some(Reply::Offer(offer)) = wait(|r| matches!(r, Reply::Offer(_))) else {
            continue;
        };
        if offer.addr == 0 || offer.server == 0 {
            continue;
        }
        STATE.lock().reply = None;
        if send(dev, xid, REQUEST, Some(&offer)).is_err() {
            continue;
        }
        match wait(|r| matches!(r, Reply::Ack(_) | Reply::Nak)) {
            Some(Reply::Ack(ack)) => {
                apply(dev, &merge(ack, &offer));
                return Ok(());
            }
            _ => continue,
        }
    }
    Err(ETIMEDOUT)
}

/// What the ACK leaves out comes from the OFFER.
fn merge(mut ack: Lease, offer: &Lease) -> Lease {
    for (a, o) in [
        (&mut ack.addr, offer.addr),
        (&mut ack.mask, offer.mask),
        (&mut ack.router, offer.router),
        (&mut ack.dns, offer.dns),
    ] {
        if *a == 0 {
            *a = o;
        }
    }
    ack
}

fn wait(done: impl Fn(&Reply) -> bool) -> Option<Reply> {
    let start = clock::uptime_ms();
    loop {
        net::poll_devices();
        if let Some(r) = STATE.lock().reply.filter(|r| done(r)) {
            return Some(r);
        }
        if clock::since(start) >= WAIT_MS || clock::sleep_ms(POLL_MS).is_err() {
            return None;
        }
    }
}

/// Linux inet_make_mask() of the address class, for a lease without a mask.
fn classful(addr: u32) -> u8 {
    match addr.to_ne_bytes()[0] {
        0..=127 => 8,
        128..=191 => 16,
        _ => 24,
    }
}

/// Linux ic_setup_if() and ic_setup_routes(): the lease replaces the
/// addresses of `dev`, and its router becomes the default route.
fn apply(dev: Dev<'_>, l: &Lease) {
    let prefixlen = if l.mask != 0 { devinet::prefixlen(l.mask) } else { classful(l.addr) };
    let mask = devinet::mask(prefixlen);
    {
        let _rtnl = net::Rtnl::lock();
        while let Some(old) = devinet::primary(dev) {
            if devinet::del(dev.net(), dev.ifindex(), old.local, Some(old.prefixlen)).is_err() {
                break;
            }
        }
        let _ = devinet::add(dev.net(), IfAddr {
            ifindex: dev.ifindex(),
            local: l.addr,
            prefixlen,
            broadcast: l.addr | !mask,
            scope: RT_SCOPE_UNIVERSE,
            flags: IFA_F_PERMANENT,
        });
        if l.router != 0 {
            let _ = fib::insert(dev.net(), fib::simple(0, 0, l.router, RTPROT_BOOT), Insert::Replace);
        }
    }
    *APPLIED.lock() = Some(*l);
    klog::info(
        c"DHCP",
        format_args!(
            "Lease applied: ip={}, mask={}, gw={}, dns={}, lease_s={}",
            Ip(l.addr),
            Ip(mask),
            Ip(l.router),
            Ip(l.dns),
            l.secs
        ),
    );
}

/// Linux /proc/net/pnp (net/ipv4/ipconfig.c pnp_seq_show()): how the
/// address came, and the name and boot servers of the lease, in the
/// resolv.conf syntax (/etc/resolv.conf may link to it).
pub fn pnp(out: &mut impl fmt::Write) -> fmt::Result {
    let Some(l) = *APPLIED.lock() else {
        return out.write_str("#MANUAL\n");
    };
    out.write_str("#PROTO: DHCP\n")?;
    if l.dns != 0 {
        writeln!(out, "nameserver {}", Ip(l.dns))?;
    }
    if l.server != 0 {
        writeln!(out, "bootserver {}", Ip(l.server))?;
    }
    Ok(())
}

/// A BOOTREQUEST from 0.0.0.0:68 to the broadcast address :67.
fn send(dev: Dev<'_>, xid: u32, kind: u8, offer: Option<&Lease>) -> Result {
    let mut msg = [0u8; MSG_MAX];
    let len = build(&mut msg, dev.mac(), xid, kind, offer);
    let udp_len = 8 + len;
    let total = 20 + udp_len;
    let mut pkt = PacketBuf::zeroed(total)?;
    let b = pkt.as_mut_slice();
    b[0] = 0x45;
    b[2..4].copy_from_slice(&(total as u16).to_be_bytes());
    b[4..6].copy_from_slice(&(xid as u16).to_be_bytes());
    b[8] = 64;
    b[9] = udp::IPPROTO_UDP;
    b[16..20].copy_from_slice(&[0xff; 4]);
    let sum = ipv4::checksum(&b[..20]);
    b[10..12].copy_from_slice(&sum.to_be_bytes());
    let u = &mut b[20..];
    u[0..2].copy_from_slice(&CLIENT_PORT.to_be_bytes());
    u[2..4].copy_from_slice(&SERVER_PORT.to_be_bytes());
    u[4..6].copy_from_slice(&(udp_len as u16).to_be_bytes());
    u[8..].copy_from_slice(&msg[..len]);
    let sum = udp::checksum(u, 0, u32::MAX);
    u[6..8].copy_from_slice(&sum.to_be_bytes());
    net_core::send(dev, ETHERTYPE_IP, &[0xff; 6], pkt.as_slice())
}

fn build(m: &mut [u8; MSG_MAX], mac: [u8; 6], xid: u32, kind: u8, offer: Option<&Lease>) -> usize {
    m[0] = BOOTREQUEST;
    m[1] = 1; // Ethernet
    m[2] = 6;
    m[4..8].copy_from_slice(&xid.to_be_bytes());
    // No address yet: ask the server to broadcast its answer.
    m[10] = 0x80;
    m[28..34].copy_from_slice(&mac);
    m[BOOTP_LEN..BOOTP_LEN + 4].copy_from_slice(&COOKIE);
    let mut at = BOOTP_LEN + 4;
    let mut opt = |code: u8, data: &[u8]| {
        m[at] = code;
        m[at + 1] = data.len() as u8;
        m[at + 2..at + 2 + data.len()].copy_from_slice(data);
        at += 2 + data.len();
    };
    opt(OPT_TYPE, &[kind]);
    let mut id = [1u8; 7];
    id[1..].copy_from_slice(&mac);
    opt(OPT_CLIENT_ID, &id);
    if let Some(o) = offer {
        opt(OPT_REQUESTED, &o.addr.to_ne_bytes());
        opt(OPT_SERVER, &o.server.to_ne_bytes());
    }
    opt(OPT_PARAMS, &[OPT_MASK, OPT_ROUTER, OPT_DNS, OPT_LEASE]);
    m[at] = OPT_END;
    (at + 1).max(MSG_MIN)
}

/// A datagram to port 68 (the UDP port handler).
fn rcv(_dev: Dev<'_>, _src: u32, sport: u16, m: &[u8]) {
    if sport != SERVER_PORT || m.len() < BOOTP_LEN + 4 || m[0] != BOOTREPLY {
        return;
    }
    if m[BOOTP_LEN..BOOTP_LEN + 4] != COOKIE {
        return;
    }
    let xid = u32::from_be_bytes([m[4], m[5], m[6], m[7]]);
    let ip = |at: usize| u32::from_ne_bytes([m[at], m[at + 1], m[at + 2], m[at + 3]]);
    let mut l = Lease { addr: ip(16), server: ip(20), ..Lease::default() };
    let mut kind = 0;
    let mut opts = &m[BOOTP_LEN + 4..];
    while let [code, rest @ ..] = opts {
        match *code {
            0 => {
                opts = rest;
                continue;
            }
            OPT_END => break,
            _ => {}
        }
        let Some((&len, rest)) = rest.split_first() else {
            return;
        };
        let len = usize::from(len);
        if len > rest.len() {
            return;
        }
        let d = &rest[..len];
        let v4 = || (len >= 4).then(|| u32::from_ne_bytes([d[0], d[1], d[2], d[3]]));
        match *code {
            OPT_TYPE if len == 1 => kind = d[0],
            OPT_MASK => l.mask = v4().unwrap_or(0),
            OPT_ROUTER => l.router = v4().unwrap_or(0),
            OPT_DNS => l.dns = v4().unwrap_or(0),
            OPT_SERVER => l.server = v4().unwrap_or(l.server),
            OPT_LEASE => l.secs = v4().map_or(0, u32::from_be),
            _ => {}
        }
        opts = &rest[len..];
    }
    let reply = match kind {
        OFFER => Reply::Offer(l),
        ACK => Reply::Ack(l),
        NAK => Reply::Nak,
        _ => return,
    };
    let mut st = STATE.lock();
    if st.xid == xid && st.xid != 0 {
        st.reply = Some(reply);
    }
}
