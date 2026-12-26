// SPDX-License-Identifier: GPL-3.0-only
//! What /sys/bus/usb and /dev/bus/usb say of the devices (Linux usbcore):
//! the root hubs, the devices on their ports and the interfaces of each.
//! Nothing here touches a controller, and descriptors are bytes from the
//! device, which may be wrong.

use core::ffi::CStr;
use core::fmt::Write;

use crate::bus::{Bus, Entry, NodeName, Object, Show};
use crate::device::Device;
use crate::errno::{Result, EINVAL, ENOENT, ENOSPC};
use crate::heap::KVec;
use crate::sync::Mutex;
use crate::text::Text;

/// Linux USB_DEVICE_MAJOR; a bus has 128 minors.
const MAJOR: u32 = 189;
const MINORS: u32 = 128;
const NODE_MODE: u32 = 0o664;
const BUSES_MAX: usize = 16;
/// The address of a root hub, and the last one that a device may have.
const ROOT: u8 = 1;
const NUMBER_MAX: u8 = 127;

pub const DEVICE_LEN: usize = 18;
pub const CONFIG_LEN: usize = 9;
const DESC_INTERFACE: u8 = 4;
const INTERFACE_LEN: usize = 9;

/// A PORTSC speed: Mb/s, as sysfs has it.
pub fn megabits(speed: u32) -> &'static str {
    match speed {
        1 => "12",
        2 => "1.5",
        3 => "480",
        4 => "5000",
        5 => "10000",
        _ => "unknown",
    }
}

/// The descriptors in `bytes`: the type of each, and all of it.
pub fn descriptors(bytes: &[u8]) -> impl Iterator<Item = (u8, &[u8])> {
    let mut rest = bytes;

    core::iter::from_fn(move || {
        let len = *rest.first()? as usize;
        let kind = *rest.get(1)?;
        // A descriptor is its length and its type at least: a shorter one
        // would never end the walk.
        let whole = rest.get(..len).filter(|_| len >= 2)?;

        rest = rest.get(len..)?;
        Some((kind, whole))
    })
}

pub fn word(bytes: &[u8], at: usize) -> Option<u16> {
    Some(u16::from_le_bytes([*bytes.get(at)?, *bytes.get(at + 1)?]))
}

/// What a device says of itself in text; empty: nothing.
#[derive(Default)]
pub struct Strings {
    pub manufacturer: KVec<u8>,
    pub product: KVec<u8>,
    pub serial: KVec<u8>,
}

/// What is known of a device.
#[derive(Default)]
pub struct Description {
    pub speed: u32,
    /// The device descriptor, and its configurations after it.
    pub descriptors: KVec<u8>,
    pub strings: Strings,
    /// How many ports it has.
    pub ports: u8,
}

struct Unit {
    bus: u8,
    number: u8,
    /// Of the root hub; 0: it is one.
    port: u8,
    desc: Description,
}

struct Interface {
    /// Of its device.
    id: (u16, u16, u16),
    class: [u8; 3],
    desc: [u8; INTERFACE_LEN],
    driver: Option<&'static CStr>,
}

/// What there is on a USB bus.
enum Usb {
    Device(Unit),
    Interface(Interface),
}

static USB: Bus<Usb> = Bus::new(c"usb");
/// The numbers of the buses that there are.
static BUSES: Mutex<[bool; BUSES_MAX]> = Mutex::new([false; BUSES_MAX]);

impl Unit {
    fn byte(&self, at: usize) -> Result<u8> {
        self.desc.descriptors.get(at).copied().ok_or(ENOENT)
    }

    fn word(&self, at: usize) -> Result<u16> {
        word(&self.desc.descriptors, at).ok_or(ENOENT)
    }

    /// Byte `at` of the first configuration, the one in use.
    fn config(&self, at: usize) -> Result<u8> {
        self.byte(DEVICE_LEN + at)
    }
}

/// A file of a device.
macro_rules! device {
    (|$unit:ident, $out:ident| $body:expr) => {
        |usb, $out| match usb {
            Usb::Device($unit) => {
                $body;
                Ok(())
            }
            _ => Err(ENOENT),
        }
    };
}

/// A file of an interface.
macro_rules! interface {
    (|$interface:ident, $out:ident| $body:expr) => {
        |usb, $out| match usb {
            Usb::Interface($interface) => {
                $body;
                Ok(())
            }
            _ => Err(ENOENT),
        }
    };
}

fn text(bytes: &[u8], out: &mut Text) -> Result {
    if bytes.is_empty() {
        return Err(ENOENT);
    }
    out.push_bytes(bytes);
    out.push_bytes(b"\n");
    Ok(())
}

impl Object for Usb {
    /// Named and written as Linux drivers/usb/core/sysfs.c does.
    const FILES: &'static [(&'static CStr, Show<Self>)] = &[
        (c"bNumInterfaces", device!(|u, out| writeln!(out, "{:2}", u.config(4)?)?)),
        (c"bConfigurationValue", device!(|u, out| writeln!(out, "{}", u.config(5)?)?)),
        (c"bmAttributes", device!(|u, out| writeln!(out, "{:2x}", u.config(7)?)?)),
        (c"bMaxPower", device!(|u, out| {
            // In units of 8 mA from USB 3 on, of 2 mA before.
            let unit = if u.desc.speed >= 4 { 8 } else { 2 };
            writeln!(out, "{}mA", u.config(8)? as u32 * unit)?
        })),
        (c"idVendor", device!(|u, out| writeln!(out, "{:04x}", u.word(8)?)?)),
        (c"idProduct", device!(|u, out| writeln!(out, "{:04x}", u.word(10)?)?)),
        (c"bcdDevice", device!(|u, out| writeln!(out, "{:04x}", u.word(12)?)?)),
        (c"bDeviceClass", device!(|u, out| writeln!(out, "{:02x}", u.byte(4)?)?)),
        (c"bDeviceSubClass", device!(|u, out| writeln!(out, "{:02x}", u.byte(5)?)?)),
        (c"bDeviceProtocol", device!(|u, out| writeln!(out, "{:02x}", u.byte(6)?)?)),
        (c"bNumConfigurations", device!(|u, out| writeln!(out, "{}", u.byte(17)?)?)),
        (c"bMaxPacketSize0", device!(|u, out| writeln!(out, "{}", u.byte(7)?)?)),
        (c"version", device!(|u, out| writeln!(out, "{:2x}.{:02x}", u.byte(3)?, u.byte(2)?)?)),
        (c"speed", device!(|u, out| writeln!(out, "{}", megabits(u.desc.speed))?)),
        (c"busnum", device!(|u, out| writeln!(out, "{}", u.bus)?)),
        (c"devnum", device!(|u, out| writeln!(out, "{}", u.number)?)),
        (c"devpath", device!(|u, out| writeln!(out, "{}", u.port)?)),
        (c"maxchild", device!(|u, out| writeln!(out, "{}", u.desc.ports)?)),
        (c"manufacturer", device!(|u, out| text(&u.desc.strings.manufacturer, out)?)),
        (c"product", device!(|u, out| text(&u.desc.strings.product, out)?)),
        (c"serial", device!(|u, out| text(&u.desc.strings.serial, out)?)),
        (c"bInterfaceNumber", interface!(|i, out| writeln!(out, "{:02x}", i.desc[2])?)),
        (c"bAlternateSetting", interface!(|i, out| writeln!(out, "{:2}", i.desc[3])?)),
        (c"bNumEndpoints", interface!(|i, out| writeln!(out, "{:02x}", i.desc[4])?)),
        (c"bInterfaceClass", interface!(|i, out| writeln!(out, "{:02x}", i.desc[5])?)),
        (c"bInterfaceSubClass", interface!(|i, out| writeln!(out, "{:02x}", i.desc[6])?)),
        (c"bInterfaceProtocol", interface!(|i, out| writeln!(out, "{:02x}", i.desc[7])?)),
        (c"modalias", interface!(|i, out| i.modalias(out)?)),
    ];
    const BLOB: &'static CStr = c"descriptors";

    fn uevent(&self, out: &mut Text) -> Result {
        match self {
            Usb::Device(u) => {
                writeln!(out, "DEVTYPE=usb_device\nDRIVER=usb")?;
                writeln!(out, "PRODUCT={:x}/{:x}/{:x}", u.word(8)?, u.word(10)?, u.word(12)?)?;
                writeln!(out, "TYPE={}/{}/{}", u.byte(4)?, u.byte(5)?, u.byte(6)?)?;
                writeln!(out, "BUSNUM={:03}\nDEVNUM={:03}", u.bus, u.number)?;
            }
            Usb::Interface(i) => {
                writeln!(out, "DEVTYPE=usb_interface")?;
                if let Some(driver) = i.driver {
                    write!(out, "DRIVER=")?;
                    text(driver.to_bytes(), out)?;
                }
                writeln!(out, "PRODUCT={:x}/{:x}/{:x}", i.id.0, i.id.1, i.id.2)?;
                writeln!(out, "TYPE={}/{}/{}", i.class[0], i.class[1], i.class[2])?;
                writeln!(out, "INTERFACE={}/{}/{}", i.desc[5], i.desc[6], i.desc[7])?;
                write!(out, "MODALIAS=")?;
                i.modalias(out)?;
            }
        }
        Ok(())
    }

    fn blob(&self) -> &[u8] {
        match self {
            Usb::Device(unit) => &unit.desc.descriptors,
            Usb::Interface(_) => &[],
        }
    }
}

impl Interface {
    fn modalias(&self, out: &mut Text) -> Result {
        let (vendor, product, version) = self.id;
        let [class, subclass, protocol] = self.class;

        write!(out, "usb:v{vendor:04X}p{product:04X}d{version:04X}")?;
        write!(out, "dc{class:02X}dsc{subclass:02X}dp{protocol:02X}")?;
        let [_, _, number, _, _, class, subclass, protocol, _] = self.desc;
        writeln!(out, "ic{class:02X}isc{subclass:02X}ip{protocol:02X}in{number:02X}")?;
        Ok(())
    }
}

/// Show the bus, on which there may be nothing.
pub fn register() -> Result {
    USB.register()
}

/// A device in /sys and /dev, with its interfaces. Dropping it takes all of
/// them out.
pub struct Shown {
    /// First: they are below the device.
    interfaces: KVec<(u8, Entry<Usb>)>,
    device: Entry<Usb>,
}

impl Shown {
    /// Show the device `number` of `bus`, on `port` of its root hub, which is
    /// `parent`; port 0: the root hub itself, on its controller.
    fn new(bus: u8, number: u8, port: u8, parent: Option<Device>, desc: Description) -> Result<Self> {
        let bytes = &desc.descriptors;
        let at = |at| word(bytes, at).ok_or(EINVAL);
        let id = (at(8)?, at(10)?, at(12)?);
        let class = [bytes[4], bytes[5], bytes[6]];
        let config = bytes.get(DEVICE_LEN + 5).copied().unwrap_or(0);
        let total = word(bytes, DEVICE_LEN + 2).unwrap_or(0) as usize;
        let mut found: KVec<[u8; INTERFACE_LEN]> = KVec::new();

        // Of the first configuration, the setting that each starts with.
        for (kind, desc) in descriptors(bytes.get(DEVICE_LEN..).unwrap_or(&[]).get(..total).unwrap_or(&[])) {
            let Some(desc) = desc.first_chunk::<INTERFACE_LEN>() else {
                continue;
            };
            if kind == DESC_INTERFACE && desc[3] == 0 && !found.iter().any(|other| other[2] == desc[2]) {
                found.push(*desc)?;
            }
        }
        let node = NodeName {
            major: MAJOR,
            minor: (bus as u32 - 1) * MINORS + number as u32 - 1,
            mode: NODE_MODE,
            name: format_args!("bus/usb/{bus:03}/{number:03}"),
        };
        let unit = Usb::Device(Unit { bus, number, port, desc });
        let device = if port == 0 {
            USB.add(unit, parent, format_args!("usb{bus}"), Some(node))?
        } else {
            USB.add(unit, parent, format_args!("{bus}-{port}"), Some(node))?
        };
        if let Some(device) = device.device() {
            let _ = device.bind_driver(c"usb");
        }
        let mut shown = Self { interfaces: KVec::new(), device };

        for desc in found.iter() {
            let number = desc[2];
            let interface = Usb::Interface(Interface { id, class, desc: *desc, driver: None });
            let name = format_args!("{bus}-{port}:{config}.{number}");

            shown.interfaces.reserve(1)?;
            let entry = USB.add(interface, shown.device.device(), name, None)?;
            shown.interfaces.push((number, entry))?;
        }
        Ok(shown)
    }

    /// The device of interface `number`.
    pub fn interface(&self, number: u8) -> Option<Device> {
        self.interfaces.iter().find(|(other, _)| *other == number)?.1.device()
    }

    /// `driver` drives interface `number`.
    pub fn drive(&self, number: u8, driver: &'static CStr) {
        let Some((_, entry)) = self.interfaces.iter().find(|(other, _)| *other == number) else {
            return;
        };
        entry.update(|usb| {
            if let Usb::Interface(interface) = usb {
                interface.driver = Some(driver);
            }
        });
        if let Some(device) = entry.device() {
            let _ = device.bind_driver(driver);
        }
    }
}

/// A root hub, and the numbers of the devices on it. Dropping it takes it
/// out of /sys: those devices have to be gone.
pub struct Hub {
    bus: u8,
    shown: Option<Shown>,
    used: u128,
    last: u8,
}

/// The descriptors that Linux makes up for a root hub.
fn root_descriptors(super_speed: bool) -> Result<KVec<u8>> {
    let usb2: [&[u8]; 4] = [
        &[18, 1, 0x00, 0x02, 9, 0, 1, 64, 0x6b, 0x1d, 0x02, 0, 0x01, 0x00, 3, 2, 1, 1],
        &[9, 2, 25, 0, 1, 1, 0, 0xe0, 0],
        &[9, DESC_INTERFACE, 0, 0, 1, 9, 0, 0, 0],
        &[7, 5, 0x81, 3, 4, 0, 12],
    ];
    let usb3: [&[u8]; 5] = [
        &[18, 1, 0x00, 0x03, 9, 0, 3, 9, 0x6b, 0x1d, 0x03, 0, 0x01, 0x00, 3, 2, 1, 1],
        &[9, 2, 31, 0, 1, 1, 0, 0xe0, 0],
        &[9, DESC_INTERFACE, 0, 0, 1, 9, 0, 0, 0],
        &[7, 5, 0x81, 3, 2, 0, 12],
        // The companion of the endpoint.
        &[6, 0x30, 0, 0, 2, 0],
    ];
    let mut all = KVec::new();

    for part in if super_speed { &usb3[..] } else { &usb2[..] } {
        extend(&mut all, part)?;
    }
    Ok(all)
}

pub fn extend(to: &mut KVec<u8>, bytes: &[u8]) -> Result {
    to.reserve(bytes.len())?;
    for byte in bytes {
        to.push(*byte)?;
    }
    Ok(())
}

impl Hub {
    /// The hub of `ports` ports of the controller `parent`, whose name in
    /// /sys is `serial`.
    pub fn new(super_speed: bool, ports: u8, parent: Option<Device>, serial: &[u8]) -> Result<Self> {
        let mut desc = Description {
            speed: if super_speed { 4 } else { 3 },
            descriptors: root_descriptors(super_speed)?,
            strings: Strings::default(),
            ports,
        };

        extend(&mut desc.strings.manufacturer, b"IR0 xhci-hcd")?;
        extend(&mut desc.strings.product, b"xHCI Host Controller")?;
        extend(&mut desc.strings.serial, serial)?;
        let bus = {
            let mut buses = BUSES.lock();
            let free = buses.iter().position(|used| !used).ok_or(ENOSPC)?;
            buses[free] = true;
            free as u8 + 1
        };
        // From here on dropping it gives the number back.
        let mut hub = Self { bus, shown: None, used: 1 << ROOT, last: ROOT };
        let shown = Shown::new(bus, ROOT, 0, parent, desc)?;
        shown.drive(0, c"hub");
        hub.shown = Some(shown);
        Ok(hub)
    }

    /// Show the device on `port`: its number, which leave() gives back.
    pub fn show(&mut self, port: u8, desc: Description) -> Result<(u8, Shown)> {
        // The next one, as Linux does: a number does not come back at once.
        let next = (self.last + 1..=NUMBER_MAX).chain(ROOT + 1..=self.last);
        let number = next.into_iter().find(|n| self.used & 1 << n == 0).ok_or(ENOSPC)?;
        let parent = self.shown.as_ref().and_then(|hub| hub.device.device());
        let shown = Shown::new(self.bus, number, port, parent, desc)?;

        self.used |= 1 << number;
        self.last = number;
        Ok((number, shown))
    }

    /// The device `number`, which nobody shows now, is gone.
    pub fn leave(&mut self, number: u8) {
        self.used &= !(1 << number);
    }

    pub fn bus(&self) -> u8 {
        self.bus
    }
}

impl Drop for Hub {
    fn drop(&mut self) {
        self.shown = None;
        BUSES.lock()[self.bus as usize - 1] = false;
    }
}
