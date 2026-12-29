// SPDX-License-Identifier: GPL-3.0-only
//! virtio-console with VIRTIO_CONSOLE_F_MULTIPORT (virtio 1.x, 5.3) on PCI
//! or MMIO: byte channels to programs of the host. The host adds, opens and
//! removes ports with messages on a control queue; port M of device N is
//! /dev/vportNpM (Linux drivers/char/virtio_console.c). A port the host
//! makes a console is not one of them: there is no hvc terminal.

use core::ffi::CStr;
use core::sync::atomic::{AtomicBool, AtomicU32, Ordering};

use crate::chrdev::{Attribute, CharDevice, Class, Dir, Node, POLLHUP, POLLIN, POLLOUT, POLLRDNORM, VIRTIO_PORTS_MAJOR};
use crate::device::Device;
use crate::dma::DmaBuf;
use crate::errno::{Result, EAGAIN, EBUSY, EFAULT, EINVAL, ENODEV, ENXIO};
use crate::heap::{self, HeapArray, KVec};
use crate::irq::{self, Handler, Registration};
use crate::klog;
use crate::sync::{Completion, SpinLock, WaitQueue};
use crate::task;
use crate::text::Text;
use crate::uio::Iter;
use crate::virtio::{Buf, Queue, Transport};

const F_MULTIPORT: u64 = 1 << 1;
/// struct virtio_console_config: max_nr_ports.
const CFG_MAX_PORTS: usize = 4;

/// Buffers of each queue.
const SLOTS: usize = 16;
const BUF_LEN: usize = 4096;
/// The most one write moves (Linux port_fops_write()).
const WRITE_MAX: usize = 32 * 1024;
/// How long to look for the device to take a control message.
const CONTROL_POLLS: u32 = 100_000_000;

/// struct virtio_console_control: le32 id, le16 event, le16 value.
const CONTROL_LEN: usize = 8;
const BAD_ID: u32 = !0;
const DEVICE_READY: u16 = 0;
const PORT_ADD: u16 = 1;
const PORT_REMOVE: u16 = 2;
const PORT_READY: u16 = 3;
const CONSOLE_PORT: u16 = 4;
const PORT_OPEN: u16 = 6;
const PORT_NAME: u16 = 7;

static CLASS: Class = Class::new(c"virtio-ports");

/// A queue and the buffers the device has, by descriptor.
struct Ring {
    queue: Queue,
    held: [Option<DmaBuf>; SLOTS],
}

impl Ring {
    fn new(transport: &Transport, index: u16) -> Result<Self> {
        let queue = transport.queue(index, SLOTS as u16)?;
        Ok(Self { queue, held: [const { None }; SLOTS] })
    }

    /// Give `len` bytes of `buf` to the device; back when the queue is full.
    fn post(&mut self, buf: DmaBuf, len: usize, device_writes: bool) -> core::result::Result<(), DmaBuf> {
        let desc = Buf { phys: buf.phys(0), len: len as u32, device_writes };
        let Ok(head) = self.queue.add(&[desc]) else {
            return Err(buf);
        };
        if let Some(slot) = self.held.get_mut(head as usize) {
            *slot = Some(buf);
        }
        Ok(())
    }

    /// The next buffer the device is done with, and how much it wrote.
    fn pop(&mut self) -> Option<(DmaBuf, usize)> {
        while let Some((head, len)) = self.queue.pop_used() {
            if let Some(buf) = self.held.get_mut(head as usize).and_then(Option::take) {
                return Some((buf, (len as usize).min(BUF_LEN)));
            }
        }
        None
    }

    fn held(&self) -> usize {
        self.held.iter().flatten().count()
    }
}

/// A queue to the device and the buffers free to fill for it.
struct Sender {
    ring: Ring,
    spare: KVec<DmaBuf>,
}

impl Sender {
    fn new(transport: &Transport, index: u16) -> Result<Self> {
        let mut spare = KVec::new();
        spare.reserve(SLOTS)?;
        Ok(Self { ring: Ring::new(transport, index)?, spare })
    }

    /// Take back what the device consumed. Whether there was anything.
    fn reclaim(&mut self) -> bool {
        let mut any = false;
        while let Some((buf, _)) = self.ring.pop() {
            self.put(buf);
            any = true;
        }
        any
    }

    /// `spare` has room for every buffer from the start.
    fn put(&mut self, buf: DmaBuf) {
        let _ = self.spare.push(buf);
    }

    fn take(&mut self) -> Option<DmaBuf> {
        self.spare.len().checked_sub(1).and_then(|last| self.spare.remove(last))
    }

    /// Buffers it has, wherever they are.
    fn len(&self) -> usize {
        self.spare.len() + self.ring.held()
    }
}

/// Data of the host a reader has not taken yet.
struct Chunk {
    buf: DmaBuf,
    off: usize,
    len: usize,
}

struct PortState {
    rx: Ring,
    tx: Sender,
    current: Option<Chunk>,
    /// A reader has `current` out while it copies.
    reading: bool,
    /// The host added it and has not removed it.
    present: bool,
    console: bool,
    /// The host's end is open.
    host: bool,
    /// Which open() has it: one at a time.
    open: Option<usize>,
    opens: usize,
    /// What the host calls it; none until it says.
    name: Option<HeapArray<u8>>,
}

impl PortState {
    fn new(transport: &Transport, id: u32) -> Result<Self> {
        // Port 0's queues are 0 and 1, the control queues 2 and 3.
        let first = if id == 0 { 0 } else { 2 * id as u16 + 2 };
        Ok(Self {
            rx: Ring::new(transport, first)?,
            tx: Sender::new(transport, first + 1)?,
            current: None,
            reading: false,
            present: false,
            console: false,
            host: false,
            open: None,
            opens: 0,
            name: None,
        })
    }

    fn has_data(&self) -> bool {
        self.current.is_some() || self.rx.queue.has_used()
    }

    /// A buffer goes back to the device to be filled.
    fn refill(&mut self, buf: DmaBuf) {
        let _ = self.rx.post(buf, BUF_LEN, true);
    }

    /// Nobody will read what has come.
    fn discard(&mut self) {
        if let Some(chunk) = self.current.take() {
            self.refill(chunk.buf);
        }
        while let Some((buf, _)) = self.rx.pop() {
            self.refill(buf);
        }
    }
}

/// What one lock protects: PCI notifies through a register all queues share.
struct Core {
    transport: Transport,
    control_rx: Ring,
    control_tx: Sender,
    ports: KVec<PortState>,
}

impl Core {
    fn new(transport: Transport, ports: u32) -> Result<Self> {
        let build = |t: &Transport| -> Result<(Ring, Sender, KVec<PortState>)> {
            let mut states = KVec::new();
            states.reserve(ports as usize)?;
            for id in 0..ports {
                states.push(PortState::new(t, id)?)?;
            }
            let mut rx = Ring::new(t, 2)?;
            let mut tx = Sender::new(t, 3)?;
            while rx.held() < rx.queue.size() as usize {
                let _ = rx.post(DmaBuf::zeroed(BUF_LEN)?, BUF_LEN, true);
            }
            while tx.len() < tx.ring.queue.size() as usize {
                tx.put(DmaBuf::zeroed(CONTROL_LEN)?);
            }
            Ok((rx, tx, states))
        };
        let (control_rx, control_tx, ports) = build(&transport).inspect_err(|_| transport.fail())?;
        Ok(Self { transport, control_rx, control_tx, ports })
    }

    /// Tell the host (Linux __send_control_msg()).
    fn send(&mut self, id: u32, event: u16, value: u16) {
        self.control_tx.reclaim();
        let mut polls = 0;
        while self.control_tx.spare.is_empty() && polls < CONTROL_POLLS {
            core::hint::spin_loop();
            self.control_tx.reclaim();
            polls += 1;
        }
        let Some(mut buf) = self.control_tx.take() else {
            klog::error(c"VIRTIO_CONSOLE", format_args!("the host takes no control messages"));
            return;
        };
        buf.write32(0, id);
        buf.write16(4, event);
        buf.write16(6, value);
        if let Err(buf) = self.control_tx.ring.post(buf, CONTROL_LEN, false) {
            self.control_tx.put(buf);
        }
        self.transport.notify(&self.control_tx.ring.queue);
    }
}

pub struct Port {
    core: &'static SpinLock<Core>,
    /// N and M of vportNpM.
    device: u32,
    id: u32,
    minor: u32,
    parent: Option<Device>,
    wait: WaitQueue,
    node: Node<Port>,
}

impl Port {
    /// `f` on the port's state and its device, locked.
    fn with<R>(&self, f: impl FnOnce(&mut PortState, &Transport) -> R) -> Result<R> {
        let mut core = self.core.lock();
        let core = &mut *core;
        let state = core.ports.get_mut(self.id as usize).ok_or(ENODEV)?;
        Ok(f(state, &core.transport))
    }

    fn send(&self, event: u16, value: u16) {
        self.core.lock().send(self.id, event, value);
    }

    /// Something a waiter may be waiting for changed.
    fn changed(&self) {
        self.wait.wake();
        self.node.notify_async();
    }

    /// Its queues have news (interrupt context).
    fn service(&self) {
        let news = self.with(|p, t| {
            if !p.present {
                return false;
            }
            let sent = p.tx.reclaim();
            // Linux in_intr(): a port nobody has open drops what comes.
            if p.open.is_none() {
                if p.rx.queue.has_used() {
                    p.discard();
                    t.notify(&p.rx.queue);
                }
                return false;
            }
            sent || p.rx.queue.has_used()
        });
        if news == Ok(true) {
            self.changed();
        }
    }

    /// Every buffer of its queues, those of an earlier life included.
    fn fill(&self) -> Result {
        while self.with(|p, _| p.rx.held() < p.rx.queue.size() as usize)? {
            let buf = DmaBuf::zeroed(BUF_LEN)?;
            // Descriptors a broken device never gave back: work with fewer.
            if self.with(|p, _| p.rx.post(buf, BUF_LEN, true).is_err())? {
                break;
            }
        }
        while self.with(|p, _| p.tx.len() < p.tx.ring.queue.size() as usize)? {
            let buf = DmaBuf::zeroed(BUF_LEN)?;
            self.with(|p, _| p.tx.put(buf))?;
        }
        self.with(|p, t| {
            p.host = false;
            p.console = false;
            p.name = None;
            p.present = true;
            t.notify(&p.rx.queue);
        })
    }

    /// The host has a port here (Linux add_port()).
    fn add(&'static self) {
        if self.with(|p, _| p.present) != Ok(true) {
            let added = self.fill().and_then(|()| {
                self.node.add(
                    self,
                    &CLASS,
                    self.parent,
                    (VIRTIO_PORTS_MAJOR, self.minor),
                    0o600,
                    format_args!("vport{}p{}", self.device, self.id),
                )
            });
            if let Err(err) = added {
                let _ = self.with(|p, _| p.present = false);
                klog::error(
                    c"VIRTIO_CONSOLE",
                    format_args!("vport{}p{}: error {}", self.device, self.id, err.to_c()),
                );
                self.send(PORT_READY, 0);
                return;
            }
        }
        self.send(PORT_READY, 1);
    }

    /// The host took it away: who has it open is told (Linux unplug_port()).
    fn remove(&'static self) {
        let _ = self.with(|p, _| {
            p.present = false;
            p.host = false;
            p.open = None;
            p.discard();
        });
        self.changed();
        self.node.remove(&CLASS);
    }

    /// The host names it, once. udev links /dev/virtio-ports/<name> to it
    /// when it hears that the attribute is there.
    fn named(&'static self, name: &[u8]) -> Result {
        let len = name.iter().position(|&b| b == 0).unwrap_or(name.len());
        if len == 0 || self.with(|p, _| p.name.is_some())? {
            return Ok(());
        }
        let name = HeapArray::new(len, |i| name.get(i).copied().unwrap_or(0))?;
        self.with(|p, _| p.name = Some(name))?;
        let dev = self.node.create_file()?;
        dev.changed()
    }

    fn host_opened(&self, open: bool) {
        let _ = self.with(|p, _| {
            p.host = open;
            p.tx.reclaim();
        });
        self.changed();
    }

    /// A buffer to fill for the host, if a write may go on.
    fn buffer(&self, file: usize) -> Result<DmaBuf> {
        self.with(|p, _| {
            if p.open != Some(file) {
                return Err(ENODEV);
            }
            p.tx.reclaim();
            if !p.host {
                return Err(EAGAIN);
            }
            p.tx.take().ok_or(EAGAIN)
        })?
    }

    /// Queue as much of `from` as there are buffers for. The device is not
    /// told yet.
    fn queue(&self, file: usize, from: &mut Iter<'_>) -> (usize, Result) {
        let mut done = 0;
        while !from.is_empty() && done < WRITE_MAX {
            let mut buf = match self.buffer(file) {
                Ok(buf) => buf,
                Err(err) => return (done, Err(err)),
            };
            let n = from.len().min(BUF_LEN);
            let copied = from.read(buf.bytes_mut(0, n));
            let queued = self.with(|p, _| {
                let queued = match copied {
                    _ if p.open != Some(file) => Err((buf, ENODEV)),
                    Ok(()) => p.tx.ring.post(buf, n, false).map_err(|buf| (buf, EAGAIN)),
                    Err(err) => Err((buf, err)),
                };
                queued.map_err(|(buf, err)| {
                    p.tx.put(buf);
                    err
                })
            });
            if let Err(err) = queued.and_then(|q| q) {
                // Another writer may be waiting for that buffer.
                self.wait.wake();
                return (done, Err(err));
            }
            done += n;
        }
        (done, Ok(()))
    }
}

impl CharDevice for Port {
    fn open(&self, _flags: u32) -> Result<usize> {
        let file = self.with(|p, _| {
            if !p.present || p.console {
                return Err(ENXIO);
            }
            if p.open.is_some() {
                return Err(EBUSY);
            }
            p.tx.reclaim();
            p.opens = p.opens.wrapping_add(1);
            p.open = Some(p.opens);
            Ok(p.opens)
        })??;
        self.send(PORT_OPEN, 1);
        Ok(file)
    }

    fn release(&self, file: usize) {
        // Not the file of a port that was unplugged, and maybe came back.
        if self.with(|p, _| p.open == Some(file)) != Ok(true) {
            return;
        }
        self.send(PORT_OPEN, 0);
        let _ = self.with(|p, t| {
            if p.open == Some(file) {
                p.open = None;
                p.discard();
                t.notify(&p.rx.queue);
            }
        });
    }

    fn read(&self, file: usize, _flags: u32, to: &mut Iter<'_>) -> Result<usize> {
        let taken = self.with(|p, _| {
            if p.open != Some(file) {
                return Err(ENODEV);
            }
            if p.reading {
                return Err(EAGAIN);
            }
            while p.current.is_none() {
                match p.rx.pop() {
                    Some((buf, 0)) => p.refill(buf),
                    Some((buf, len)) => p.current = Some(Chunk { buf, off: 0, len }),
                    None if p.host => return Err(EAGAIN),
                    // Nobody at the other end: end of file.
                    None => return Ok(None),
                }
            }
            p.reading = true;
            Ok(p.current.take())
        })??;
        let Some(mut chunk) = taken else {
            return Ok(0);
        };
        let want = to.len().min(chunk.len - chunk.off);
        let n = to.write(chunk.buf.bytes(chunk.off, want));
        chunk.off += n;
        let more = self.with(|p, t| {
            p.reading = false;
            if p.open == Some(file) && chunk.off < chunk.len {
                p.current = Some(chunk);
            } else {
                p.refill(chunk.buf);
                t.notify(&p.rx.queue);
            }
            p.has_data() || !p.host
        })?;
        // A reader that found this one copying.
        if more {
            self.wait.wake();
        }
        if n == 0 && want > 0 { Err(EFAULT) } else { Ok(n) }
    }

    fn write(&self, file: usize, _flags: u32, from: &mut Iter<'_>) -> Result<usize> {
        let (done, end) = self.queue(file, from);
        if done > 0 {
            self.with(|p, t| t.notify(&p.tx.ring.queue))?;
            return Ok(done);
        }
        end.map(|()| 0)
    }

    fn ready(&self, file: usize, dir: Dir) -> bool {
        self.with(|p, _| {
            if p.open != Some(file) {
                return true;
            }
            match dir {
                Dir::Read => !p.reading && (p.has_data() || !p.host),
                Dir::Write => {
                    p.tx.reclaim();
                    p.host && !p.tx.spare.is_empty()
                }
            }
        }) != Ok(false)
    }

    fn poll(&self, file: usize) -> u32 {
        let (open, host) = self.with(|p, _| (p.open == Some(file), p.host)).unwrap_or((false, false));
        if !open {
            return POLLHUP;
        }
        let mut events = if host { 0 } else { POLLHUP };
        if self.ready(file, Dir::Read) {
            events |= POLLIN | POLLRDNORM;
        }
        if self.ready(file, Dir::Write) {
            events |= POLLOUT;
        }
        events
    }

    fn wait_queue(&self) -> &WaitQueue {
        &self.wait
    }
}

impl Attribute for Port {
    const NAME: &'static CStr = c"name";

    fn show(&self, out: &mut Text<'_>) -> Result {
        self.with(|p, _| {
            if let Some(name) = &p.name {
                out.push_bytes(name);
            }
            out.push_bytes(b"\n");
        })
    }
}

struct Console {
    core: &'static SpinLock<Core>,
    ports: &'static [Port],
    irq: SpinLock<Option<Registration>>,
    next: Option<&'static Console>,
}

/// Every device, for the worker; never one less.
static CONSOLES: SpinLock<Option<&'static Console>> = SpinLock::new(None);
static DEVICES: AtomicU32 = AtomicU32::new(0);
static MINORS: AtomicU32 = AtomicU32::new(0);
/// Control messages came: adding a port sleeps, so a thread reads them.
static CONTROL: Completion = Completion::new();
static WORKER: AtomicBool = AtomicBool::new(false);

impl Handler for Console {
    fn handle(&self) {
        let control = {
            let core = self.core.lock();
            if core.transport.ack_interrupt().is_none() {
                return;
            }
            core.control_rx.queue.has_used()
        };
        if control {
            CONTROL.complete();
        }
        for port in self.ports {
            port.service();
        }
    }
}

impl Console {
    /// Every control message that came (Linux control_work_handler()).
    fn control_work(&self) {
        loop {
            let Some((buf, len)) = self.core.lock().control_rx.pop() else {
                return;
            };
            if len >= CONTROL_LEN {
                self.message(&buf, len);
            }
            let mut core = self.core.lock();
            let _ = core.control_rx.post(buf, BUF_LEN, true);
            core.transport.notify(&core.control_rx.queue);
        }
    }

    fn message(&self, buf: &DmaBuf, len: usize) {
        let (id, event, value) = (buf.read32(0), buf.read16(4), buf.read16(6));
        let Some(port) = self.ports.get(id as usize) else {
            klog::error(c"VIRTIO_CONSOLE", format_args!("message {} for port {} of {}", event, id, self.ports.len()));
            return;
        };
        if event == PORT_ADD {
            port.add();
            return;
        }
        if port.with(|p, _| p.present) != Ok(true) {
            return;
        }
        match event {
            PORT_REMOVE => port.remove(),
            CONSOLE_PORT if value != 0 => {
                let _ = port.with(|p, _| p.console = true);
                klog::info(
                    c"VIRTIO_CONSOLE",
                    format_args!("vport{}p{} is a console: no hvc terminal", port.device, port.id),
                );
            }
            PORT_NAME => {
                if let Err(err) = port.named(buf.bytes(CONTROL_LEN, len - CONTROL_LEN)) {
                    klog::error(
                        c"VIRTIO_CONSOLE",
                        format_args!("vport{}p{}: name: error {}", port.device, port.id, err.to_c()),
                    );
                }
            }
            PORT_OPEN => port.host_opened(value != 0),
            _ => {}
        }
    }
}

extern "C" fn worker() {
    loop {
        let _ = CONTROL.wait_killable();
        let mut next = *CONSOLES.lock();
        while let Some(console) = next {
            console.control_work();
            next = console.next;
        }
    }
}

pub fn probe(transport: Transport) -> Result {
    let features = transport.negotiate(F_MULTIPORT)?;
    let max = transport.config_read32(CFG_MAX_PORTS);
    if features & F_MULTIPORT == 0 {
        klog::info(c"VIRTIO_CONSOLE", format_args!("one console and no ports: not driven"));
        transport.fail();
        return Err(ENODEV);
    }
    // Two queues each and the two of control, numbered with 16 bits.
    if max == 0 || max > u16::MAX as u32 / 2 - 1 {
        transport.fail();
        return Err(EINVAL);
    }
    if !WORKER.swap(true, Ordering::AcqRel) {
        if let Err(err) = task::spawn_kernel(c"virtio_console", worker) {
            WORKER.store(false, Ordering::Release);
            transport.fail();
            return Err(err);
        }
    }
    let parent = transport.sysfs_device();
    let irq = transport.irq();
    let core = heap::leak(SpinLock::new(Core::new(transport, max)?))?;
    let console = attach(core, max, parent, irq).inspect_err(|_| core.lock().transport.fail())?;
    *CONSOLES.lock() = Some(console);
    let mut core = core.lock();
    core.transport.ready();
    core.transport.notify(&core.control_rx.queue);
    core.send(BAD_ID, DEVICE_READY, 1);
    Ok(())
}

/// The ports of a device and its interrupt.
fn attach(core: &'static SpinLock<Core>, max: u32, parent: Option<Device>, irq: u32) -> Result<&'static Console> {
    let device = DEVICES.fetch_add(1, Ordering::Relaxed);
    let first = MINORS.fetch_add(max, Ordering::Relaxed);
    let ports = HeapArray::new(max as usize, |i| Port {
        core,
        device,
        id: i as u32,
        minor: first + i as u32,
        parent,
        wait: WaitQueue::new(),
        node: Node::new(),
    })?;
    let console = heap::leak(Console {
        core,
        ports: ports.leak(),
        irq: SpinLock::new(None),
        next: *CONSOLES.lock(),
    })?;
    *console.irq.lock() = Some(irq::request(irq, console, c"virtio_console")?);
    klog::info(c"VIRTIO_CONSOLE", format_args!("device {}: {} ports at most", device, max));
    Ok(console)
}
