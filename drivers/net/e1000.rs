// SPDX-License-Identifier: GPL-3.0-only
//! Intel gigabit Ethernet: the 8254x PCI cards (Linux e1000) and the 82574L
//! (Linux e1000e), the default card of QEMU, VirtualBox and VMware. Registers
//! and descriptors are those of Intel's software developer's manual for the
//! 8254x (317453) and the 82574 datasheet; both take legacy descriptors.
//! Frames are copied to and from buffers made at probe: each descriptor has
//! its own, so nothing is allocated with interrupts off.

use core::ffi::CStr;
use core::sync::atomic::{AtomicUsize, Ordering};

use crate::clock;
use crate::dma::{self, DmaBuf};
use crate::errno::{Result, EADDRNOTAVAIL, EINVAL, EIO, EMSGSIZE, ENETDOWN, ENOBUFS, ENODEV, ENOSPC, ENXIO};
use crate::heap::KVec;
use crate::irq::{self, Handler, Msi, Registration};
use crate::klog;
use crate::mmio::Regs;
use crate::net::{self, NetDev, ETH_ALEN};
use crate::pci;
use crate::sync::SpinLock;

const VENDOR_INTEL: u16 = 0x8086;
const REGS_BAR: u8 = 0;
const REGS_LEN: usize = 0x2_0000;

const CTRL: usize = 0x0000;
const STATUS: usize = 0x0008;
const EERD: usize = 0x0014;
const CTRL_EXT: usize = 0x0018;
const FCAL: usize = 0x0028;
const FCAH: usize = 0x002c;
const FCT: usize = 0x0030;
/// Reading it clears it, and lowers the interrupt line.
const ICR: usize = 0x00c0;
const ITR: usize = 0x00c4;
const ICS: usize = 0x00c8;
const IMS: usize = 0x00d0;
const IMC: usize = 0x00d8;
const RCTL: usize = 0x0100;
const FCTTV: usize = 0x0170;
const TCTL: usize = 0x0400;
const TIPG: usize = 0x0410;
/// Each ring's registers start at the same offsets.
const RX_RING: usize = 0x2800;
const TX_RING: usize = 0x3800;
const RING_BASE_LOW: usize = 0x00;
const RING_BASE_HIGH: usize = 0x04;
const RING_LEN: usize = 0x08;
const RING_HEAD: usize = 0x10;
const RING_TAIL: usize = 0x18;
const TXDCTL: usize = TX_RING + 0x28;
/// Frames lost for want of a receive descriptor; reading it clears it.
const MPC: usize = 0x4010;
const MTA: usize = 0x5200;
const MTA_WORDS: usize = 128;
const RAL0: usize = 0x5400;
const RAH0: usize = 0x5404;

const CTRL_LRST: u32 = 1 << 3;
const CTRL_ASDE: u32 = 1 << 5;
const CTRL_SLU: u32 = 1 << 6;
const CTRL_ILOS: u32 = 1 << 7;
const CTRL_FRCSPD: u32 = 1 << 11;
const CTRL_FRCDPX: u32 = 1 << 12;
const CTRL_RST: u32 = 1 << 26;
const CTRL_RFCE: u32 = 1 << 27;
const CTRL_TFCE: u32 = 1 << 28;
const CTRL_VME: u32 = 1 << 30;
const CTRL_PHY_RST: u32 = 1 << 31;
const CTRL_EXT_DRV_LOAD: u32 = 1 << 28;
const STATUS_FD: u32 = 1 << 0;
const STATUS_LU: u32 = 1 << 1;
const INT_LSC: u32 = 1 << 2;
const INT_RXDMT0: u32 = 1 << 4;
const INT_RXO: u32 = 1 << 6;
const INT_RXT0: u32 = 1 << 7;
/// Transmitted descriptors need no interrupt: the next frame takes them back.
const INT_ENABLED: u32 = INT_LSC | INT_RXDMT0 | INT_RXO | INT_RXT0;
const RCTL_EN: u32 = 1 << 1;
/// Every multicast frame: the stack has no filter list to give the card.
const RCTL_MPE: u32 = 1 << 4;
const RCTL_BAM: u32 = 1 << 15;
/// Strip the CRC. BSIZE and LPE stay 0: 2 KiB buffers, no longer frames.
const RCTL_SECRC: u32 = 1 << 26;
const TCTL_EN: u32 = 1 << 1;
/// Pad short frames, and Linux's collision threshold and distance.
const TCTL_PSP: u32 = 1 << 3;
const TCTL_RTLC: u32 = 1 << 24;
const TCTL_SETUP: u32 = TCTL_EN | TCTL_PSP | TCTL_RTLC | 15 << 4 | 64 << 12;
/// The manual's inter-packet gap for copper: IPGT 8, IPGR1 8, IPGR2 6.
const TIPG_COPPER: u32 = 8 | 8 << 10 | 6 << 20;
/// Write each finished descriptor back on its own.
const TXDCTL_WRITEBACK: u32 = 1 << 24 | 1 << 16;
/// Reserved on the 8254x; the 82574L must have it set.
const TXDCTL_COUNT_DESC: u32 = 1 << 22;
/// At most 20000 interrupts per second, in units of 256 ns (Linux's cap).
const ITR_20K: u32 = 195;
const RAH_VALID: u32 = 1 << 31;
const EERD_START: u32 = 1 << 0;

const DESC_LEN: usize = 16;
const DESC_LENGTH: usize = 8;
/// Receive: status and errors, after the length and the checksum.
const DESC_RX_STATUS: usize = 12;
const RX_DD: u32 = 1 << 0;
const RX_EOP: u32 = 1 << 1;
/// CE, SE, SEQ, CXE and RXE, in the byte after the status.
const RX_ERRORS: u32 = 0x97 << 8;
const DESC_TX_STATUS: usize = 12;
const TX_DD: u8 = 1 << 0;
/// Excess and late collisions: the frame did not leave.
const TX_ERRORS: u8 = 1 << 1 | 1 << 2;
/// EOP, IFCS and RS, above the length: a whole frame, add its CRC, report.
const TX_COMMAND: u32 = (1 << 0 | 1 << 1 | 1 << 3) << 24;

const RX_COUNT: usize = 256;
const TX_COUNT: usize = 128;
/// Received descriptors go back to the card this many at a time.
const RX_BATCH: usize = 16;
const BUF_LEN: usize = 2048;
/// Buffers that share one contiguous allocation.
const BUFS_PER_CHUNK: usize = 8;
const ETH_HLEN: usize = 14;
/// A whole Ethernet frame, a VLAN tag included, without its CRC.
const FRAME_MAX: usize = 1518;
const RESET_MS: u32 = 20;
const EERD_TRIES: u32 = 10;
const MAX_CARDS: usize = 4;

/// A card this driver knows, and which of the two families it is of.
struct Model {
    device: u16,
    express: bool,
}

const MODELS: &[Model] = &[
    Model { device: 0x100e, express: false }, // 82540EM
    Model { device: 0x100f, express: false }, // 82545EM
    Model { device: 0x10d3, express: true },  // 82574L
];

impl Model {
    fn name(&self) -> &'static CStr {
        if self.express { c"e1000e" } else { c"e1000" }
    }

    /// EERD: where the word's address goes, and the bit that says done.
    fn eerd(&self) -> (u32, u32) {
        if self.express { (2, 1 << 1) } else { (8, 1 << 4) }
    }
}

/// The buffers of a ring, one per descriptor.
struct Bufs(KVec<DmaBuf>);

impl Bufs {
    fn new(count: usize) -> Result<Self> {
        let mut chunks = KVec::new();
        for _ in 0..count.div_ceil(BUFS_PER_CHUNK) {
            chunks.push(DmaBuf::zeroed(BUFS_PER_CHUNK * BUF_LEN)?)?;
        }
        Ok(Self(chunks))
    }

    fn phys(&self, i: usize) -> u64 {
        self.0.get(i / BUFS_PER_CHUNK).map_or(0, |c| c.phys(i % BUFS_PER_CHUNK * BUF_LEN))
    }

    fn frame(&self, i: usize, len: usize) -> &[u8] {
        self.0.get(i / BUFS_PER_CHUNK).map_or(&[], |c| c.bytes(i % BUFS_PER_CHUNK * BUF_LEN, len))
    }

    fn fill(&mut self, i: usize, frame: &[u8]) {
        if let Some(c) = self.0.get_mut(i / BUFS_PER_CHUNK) {
            c.write_bytes(i % BUFS_PER_CHUNK * BUF_LEN, frame);
        }
    }
}

/// Tell the card where a ring is; it is empty, and its engine off.
fn set_ring(regs: &Regs, ring: usize, desc: &DmaBuf) {
    let base = desc.phys(0);
    regs.write32(ring + RING_BASE_LOW, base as u32);
    regs.write32(ring + RING_BASE_HIGH, (base >> 32) as u32);
    regs.write32(ring + RING_LEN, desc.len() as u32);
    regs.write32(ring + RING_HEAD, 0);
    regs.write32(ring + RING_TAIL, 0);
}

/// The receive side: what the interrupt and the stack's polls look at.
struct Rx {
    regs: Regs,
    desc: DmaBuf,
    bufs: Bufs,
    /// The next descriptor the card fills.
    next: usize,
    /// Inside a frame longer than a buffer: dropped until its end.
    skipping: bool,
    /// The interface is up; the card runs only then.
    dev: Option<NetDev>,
    link: bool,
    express: bool,
}

/// The send side, taken under the device's transmit lock.
struct Tx {
    regs: Regs,
    desc: DmaBuf,
    bufs: Bufs,
    /// The next descriptor to fill, and the oldest the card may still have:
    /// equal when it has none.
    next: usize,
    clean: usize,
    up: bool,
}

/// Dropped in this order: the handler goes before its message's IRQ.
struct Irq {
    registration: Registration,
    _msi: Option<Msi>,
}

/// Locks in that order: rx, then tx.
struct Card {
    rx: SpinLock<Option<Rx>>,
    tx: SpinLock<Option<Tx>>,
    irq: SpinLock<Option<Irq>>,
}

static CARDS: [Card; MAX_CARDS] = [const { Card::new() }; MAX_CARDS];
static NEXT: AtomicUsize = AtomicUsize::new(0);

impl Rx {
    fn new(regs: Regs, express: bool) -> Result<Self> {
        Ok(Self {
            regs,
            desc: DmaBuf::zeroed(RX_COUNT * DESC_LEN)?,
            bufs: Bufs::new(RX_COUNT)?,
            next: 0,
            skipping: false,
            dev: None,
            link: false,
            express,
        })
    }

    /// Hand every buffer but one to the card (head == tail is an empty
    /// ring) and start receiving.
    fn start(&mut self) {
        for i in 0..RX_COUNT {
            self.desc.write64(i * DESC_LEN, self.bufs.phys(i));
            self.desc.write64(i * DESC_LEN + DESC_LENGTH, 0);
        }
        self.next = 0;
        self.skipping = false;
        set_ring(&self.regs, RX_RING, &self.desc);
        dma::wmb();
        self.regs.write32(RCTL, RCTL_EN | RCTL_MPE | RCTL_BAM | RCTL_SECRC);
        self.regs.write32(RX_RING + RING_TAIL, RX_COUNT as u32 - 1);
    }

    /// The descriptors up to `last` are the card's again.
    fn give_back(&self, last: usize) {
        dma::wmb();
        self.regs.write32(RX_RING + RING_TAIL, last as u32);
    }

    /// Received frames to the stack, a ring's worth at most. True: there
    /// may be more.
    fn receive(&mut self) -> bool {
        let Some(dev) = self.dev else {
            return false;
        };
        let mut done = 0;
        while done < RX_COUNT {
            let i = self.next;
            let at = i * DESC_LEN;
            if self.desc.read32(at + DESC_RX_STATUS) & RX_DD == 0 {
                break;
            }
            // The rest of the descriptor and the frame, after its DD.
            dma::rmb();
            let status = self.desc.read32(at + DESC_RX_STATUS);
            let len = self.desc.read16(at + DESC_LENGTH) as usize;
            let last = status & RX_EOP != 0;
            if self.skipping || !last {
                if last {
                    dev.count_rx_error();
                }
                self.skipping = !last;
            } else if status & RX_ERRORS != 0 || !(ETH_HLEN..=FRAME_MAX).contains(&len) {
                dev.count_rx_error();
            } else {
                dev.rx(self.bufs.frame(i, len));
            }
            self.desc.write32(at + DESC_RX_STATUS, 0);
            self.next = (i + 1) % RX_COUNT;
            done += 1;
            if done % RX_BATCH == 0 {
                self.give_back(i);
            }
        }
        if done % RX_BATCH != 0 {
            self.give_back((self.next + RX_COUNT - 1) % RX_COUNT);
        }
        done == RX_COUNT
    }
}

impl Tx {
    fn new(regs: Regs) -> Result<Self> {
        Ok(Self {
            regs,
            desc: DmaBuf::zeroed(TX_COUNT * DESC_LEN)?,
            bufs: Bufs::new(TX_COUNT)?,
            next: 0,
            clean: 0,
            up: false,
        })
    }

    /// Start with an empty ring: what the card had not sent is dropped.
    fn start(&mut self) {
        self.regs.write32(TCTL, TCTL_PSP);
        for i in 0..TX_COUNT {
            self.desc.write64(i * DESC_LEN, self.bufs.phys(i));
            self.desc.write64(i * DESC_LEN + DESC_LENGTH, 0);
        }
        self.next = 0;
        self.clean = 0;
        set_ring(&self.regs, TX_RING, &self.desc);
        self.regs.write32(TCTL, TCTL_SETUP);
        self.up = true;
    }

    /// Take back the descriptors the card is done with.
    fn reclaim(&mut self, dev: NetDev) {
        while self.clean != self.next {
            let status = self.desc.read8(self.clean * DESC_LEN + DESC_TX_STATUS);
            if status & TX_DD == 0 {
                break;
            }
            if status & TX_ERRORS != 0 {
                dev.count_tx_error();
            }
            self.clean = (self.clean + 1) % TX_COUNT;
        }
    }

    fn send(&mut self, dev: NetDev, frame: &[u8]) -> Result {
        if !self.up {
            return Err(ENETDOWN);
        }
        if frame.len() < ETH_HLEN {
            return Err(EINVAL);
        }
        if frame.len() > FRAME_MAX {
            return Err(EMSGSIZE);
        }
        self.reclaim(dev);
        let i = self.next;
        let next = (i + 1) % TX_COUNT;
        if next == self.clean {
            return Err(ENOBUFS);
        }
        // The card gave the buffer back: write it only after seeing so.
        dma::rmb();
        self.bufs.fill(i, frame);
        let at = i * DESC_LEN;
        self.desc.write32(at + DESC_TX_STATUS, 0);
        self.desc.write32(at + DESC_LENGTH, TX_COMMAND | frame.len() as u32);
        self.next = next;
        dma::wmb();
        self.regs.write32(TX_RING + RING_TAIL, next as u32);
        dev.count_tx(frame.len());
        Ok(())
    }
}

impl Card {
    const fn new() -> Self {
        Self {
            rx: SpinLock::new(None),
            tx: SpinLock::new_leaf(None),
            irq: SpinLock::new(None),
        }
    }

    fn has_irq(&self) -> bool {
        self.irq.lock().is_some()
    }

    /// Serve the causes in `icr`. True: frames may still wait.
    fn service(&self, icr: u32) -> bool {
        let mut guard = self.rx.lock();
        let Some(rx) = guard.as_mut() else {
            return false;
        };
        let more = rx.receive();
        if let (Some(dev), true) = (rx.dev, icr & INT_RXO != 0) {
            dev.count_rx_overrun(rx.regs.read32(MPC));
        }
        if icr & INT_LSC != 0 {
            self.update_link(rx);
        }
        more
    }

    /// The carrier follows STATUS. Under the receive lock, so that the last
    /// to look is the last to say.
    fn update_link(&self, rx: &mut Rx) {
        let Some(dev) = rx.dev else {
            return;
        };
        let status = rx.regs.read32(STATUS);
        let link = status & STATUS_LU != 0;
        if link == rx.link {
            return;
        }
        rx.link = link;
        if !link {
            // Without a link the card keeps what it had not sent, and would
            // send it, stale, with the next one (Linux resets it too).
            if let Some(tx) = self.tx.lock().as_mut() {
                tx.start();
            }
        }
        dev.set_carrier(link);
        // Not the name: rtnl guards it, and an interrupt may run this.
        let [.., a, b, c] = dev.mac();
        if link {
            let mbps = match status >> 6 & 3 {
                0 => 10,
                1 => 100,
                _ => 1000,
            };
            let duplex = if status & STATUS_FD != 0 { "full" } else { "half" };
            klog::info(
                c"E1000",
                format_args!("{a:02x}:{b:02x}:{c:02x}: link up, {mbps} Mb/s, {duplex} duplex"),
            );
        } else {
            klog::info(c"E1000", format_args!("{a:02x}:{b:02x}:{c:02x}: link down"));
        }
    }
}

impl Handler for Card {
    fn handle(&self) {
        let Some(regs) = self.rx.lock().as_ref().filter(|rx| rx.dev.is_some()).map(|rx| rx.regs)
        else {
            return;
        };
        let icr = regs.read32(ICR);
        // Another card on the line raised it.
        if icr & INT_ENABLED == 0 {
            return;
        }
        if self.service(icr) {
            // Reading ICR lowered the line: raise it again for the rest.
            regs.write32(ICS, INT_RXT0);
        }
    }
}

impl net::Driver for Card {
    fn xmit(&self, dev: NetDev, frame: &[u8]) -> Result {
        let result = match self.tx.lock().as_mut() {
            Some(tx) => tx.send(dev, frame),
            None => Err(ENODEV),
        };
        if result.is_err() {
            dev.count_tx_error();
        }
        result
    }

    fn poll(&self, _dev: NetDev) {
        // Nothing but a poll reads the causes of a card without a line.
        let icr = if self.has_irq() {
            0
        } else {
            self.rx.lock().as_ref().map_or(0, |rx| rx.regs.read32(ICR))
        };
        self.service(icr);
    }

    fn open(&self, dev: NetDev) -> Result {
        let has_irq = self.has_irq();
        let mut guard = self.rx.lock();
        let rx = guard.as_mut().ok_or(ENODEV)?;
        let regs = rx.regs;
        setup(&regs, rx.express);
        set_station(&regs, dev.mac());
        if let Some(tx) = self.tx.lock().as_mut() {
            tx.start();
        }
        rx.start();
        rx.dev = Some(dev);
        if has_irq {
            regs.write32(IMS, INT_ENABLED);
        }
        // After the mask: a link that comes from now on interrupts.
        self.update_link(rx);
        Ok(())
    }

    fn stop(&self, dev: NetDev) {
        let mut guard = self.rx.lock();
        let Some(rx) = guard.as_mut() else {
            return;
        };
        rx.regs.write32(IMC, !0);
        rx.dev = None;
        rx.link = false;
        if let Some(tx) = self.tx.lock().as_mut() {
            tx.up = false;
        }
        let regs = rx.regs;
        drop(guard);
        // It sleeps; nobody else uses the card any more.
        reset(&regs);
        dev.set_carrier(false);
    }

    fn set_mac(&self, _dev: NetDev, mac: [u8; ETH_ALEN]) -> Result {
        if !is_station(&mac) {
            return Err(EADDRNOTAVAIL);
        }
        if let Some(rx) = self.rx.lock().as_ref() {
            set_station(&rx.regs, mac);
        }
        Ok(())
    }
}

/// Stop the card, whatever a loader or a driver left it doing: no DMA and
/// no interrupt. The reset loads the address registers from the EEPROM.
fn reset(regs: &Regs) {
    regs.write32(IMC, !0);
    regs.write32(RCTL, 0);
    regs.write32(TCTL, TCTL_PSP);
    let _ = regs.read32(STATUS);
    // Transfers under way end before the reset (the manual's 10 ms).
    let _ = clock::sleep_ms(10);
    regs.write32(CTRL, regs.read32(CTRL) | CTRL_RST);
    let _ = clock::sleep_ms(RESET_MS);
    regs.write32(IMC, !0);
    let _ = regs.read32(ICR);
}

/// Everything but the rings and the address, after a reset.
fn setup(regs: &Regs, express: bool) {
    let mut ctrl = regs.read32(CTRL);
    ctrl &= !(CTRL_LRST | CTRL_ILOS | CTRL_FRCSPD | CTRL_FRCDPX | CTRL_RST);
    ctrl &= !(CTRL_RFCE | CTRL_TFCE | CTRL_VME | CTRL_PHY_RST);
    ctrl |= CTRL_SLU;
    let mut txdctl = TXDCTL_WRITEBACK;
    if express {
        // The card's firmware leaves it to the driver.
        regs.write32(CTRL_EXT, regs.read32(CTRL_EXT) | CTRL_EXT_DRV_LOAD);
        txdctl |= TXDCTL_COUNT_DESC;
    } else {
        ctrl |= CTRL_ASDE;
    }
    regs.write32(CTRL, ctrl);
    for flow_control in [FCAL, FCAH, FCT, FCTTV] {
        regs.write32(flow_control, 0);
    }
    for i in 0..MTA_WORDS {
        regs.write32(MTA + 4 * i, 0);
    }
    regs.write32(TIPG, TIPG_COPPER);
    regs.write32(TXDCTL, txdctl);
    regs.write32(ITR, ITR_20K);
}

/// The address the card receives for.
fn set_station(regs: &Regs, mac: [u8; ETH_ALEN]) {
    regs.write32(RAL0, u32::from_le_bytes([mac[0], mac[1], mac[2], mac[3]]));
    regs.write32(RAH0, u32::from_le_bytes([mac[4], mac[5], 0, 0]) | RAH_VALID);
}

/// Linux is_valid_ether_addr(): unicast and not zero.
fn is_station(mac: &[u8; ETH_ALEN]) -> bool {
    mac[0] & 1 == 0 && mac.iter().any(|&b| b != 0)
}

fn eeprom_word(regs: &Regs, model: &Model, word: u32) -> Result<u16> {
    let (shift, done) = model.eerd();
    regs.write32(EERD, word << shift | EERD_START);
    for _ in 0..EERD_TRIES {
        let value = regs.read32(EERD);
        if value & done != 0 {
            return Ok((value >> 16) as u16);
        }
        let _ = clock::sleep_ms(1);
    }
    Err(EIO)
}

/// The address that the reset loaded, or else the EEPROM's first words.
fn mac_of(regs: &Regs, model: &Model) -> Result<[u8; ETH_ALEN]> {
    let mut mac = [0u8; ETH_ALEN];
    let high = regs.read32(RAH0);
    mac[..4].copy_from_slice(&regs.read32(RAL0).to_le_bytes());
    mac[4..].copy_from_slice(&high.to_le_bytes()[..2]);
    if high & RAH_VALID == 0 || !is_station(&mac) {
        for (word, bytes) in mac.chunks_exact_mut(2).enumerate() {
            bytes.copy_from_slice(&eeprom_word(regs, model, word as u32)?.to_le_bytes());
        }
    }
    if is_station(&mac) { Ok(mac) } else { Err(EADDRNOTAVAIL) }
}

fn request_msi(function: &pci::Function, card: &'static Card, name: &'static CStr) -> Result<Irq> {
    let msi = Msi::alloc()?;
    let registration = irq::request(msi.irq(), card, name)?;
    function.enable_msi(&msi)?;
    Ok(Irq { registration, _msi: Some(msi) })
}

/// A message of its own, or the INTx line, which other cards may share. The
/// 8254x get the line even if they have the capability: their messages have
/// errata, and Linux does not use them.
fn request_irq(function: &pci::Function, model: &Model, card: &'static Card) -> Result<Irq> {
    if model.express {
        if let Ok(irq) = request_msi(function, card, model.name()) {
            return Ok(irq);
        }
    }
    let line = function.irq_line().ok_or(ENXIO)?;
    Ok(Irq { registration: irq::request(line, card, model.name())?, _msi: None })
}

fn attach(function: &pci::Function, model: &Model) -> Result {
    let bar = function.bar(REGS_BAR).ok_or(ENXIO)?;
    let card = CARDS.get(NEXT.load(Ordering::Relaxed)).ok_or(ENOSPC)?;
    let regs = Regs::map(bar, REGS_LEN)?;
    function.enable();
    reset(&regs);
    let mac = mac_of(&regs, model)?;
    let rx = Rx::new(regs, model.express)?;
    let tx = Tx::new(regs)?;
    *card.rx.lock() = Some(rx);
    *card.tx.lock() = Some(tx);
    // Without an interrupt the stack polls the card.
    let irq = request_irq(function, model, card).ok();
    let line = irq.as_ref().map(|irq| &irq.registration);
    let dev = net::register(card, mac, function.sysfs_device(), line)?;
    // It comes with the link, once the interface is up.
    dev.set_carrier(false);
    let polled = irq.is_none();
    *card.irq.lock() = irq;
    NEXT.fetch_add(1, Ordering::Relaxed);
    klog::info(
        c"E1000",
        format_args!(
            "{:04x} at {:02x}:{:02x}.{}, {:02x}:{:02x}:{:02x}:{:02x}:{:02x}:{:02x}{}",
            model.device, function.bus, function.slot, function.func,
            mac[0], mac[1], mac[2], mac[3], mac[4], mac[5],
            if polled { ", polled" } else { "" }
        ),
    );
    Ok(())
}

/// Every card there is. One that fails does not stop the others.
fn probe() -> Result {
    let mut found = Err(ENODEV);
    for function in pci::functions() {
        if function.vendor() != VENDOR_INTEL {
            continue;
        }
        let id = function.device();
        let Some(model) = MODELS.iter().find(|m| m.device == id) else {
            continue;
        };
        found = attach(&function, model);
        match found {
            Ok(()) => {
                if let Some(dev) = function.sysfs_device() {
                    let _ = dev.bind_driver(model.name());
                }
            }
            Err(err) => klog::error(c"E1000", format_args!("{id:04x}: probe failed: {err:?}")),
        }
    }
    found
}

net_driver!(e1000_driver, c"e1000", probe);
