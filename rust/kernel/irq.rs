// SPDX-License-Identifier: GPL-3.0-only
//! Interrupts through `<ir0/irq.h>` and `<ir0/msi.h>`.

use core::ffi::{c_void, CStr};

use crate::bindings;
use crate::errno::{from_c, Result};

/// What runs, in interrupt context, when the IRQ fires. It must not sleep.
pub trait Handler: Sync + 'static {
    fn handle(&self);
}

extern "C" fn trampoline<T: Handler>(_irq: u32, data: *mut c_void) {
    // SAFETY: request() passed a &'static T as data.
    let handler = unsafe { &*(data as *const T) };
    handler.handle();
}

/// A handler installed on an IRQ. Dropping it removes the handler: stop the
/// device from raising the IRQ first.
pub struct Registration {
    irq: u32,
    /// The handler, which tells ours from the others of a shared line.
    data: *mut c_void,
}

// SAFETY: data is only compared, never read through.
unsafe impl Send for Registration {}

/// Run `handler` whenever `irq` fires. A PCI line may have the handlers of
/// other cards too: ours asks its device whether it raised the line.
pub fn request<T: Handler>(irq: u32, handler: &'static T, name: &'static CStr) -> Result<Registration> {
    let data = handler as *const T as *mut c_void;
    // SAFETY: the handler and the name live for ever, and the trampoline
    // reads data as the T it was made for.
    from_c(unsafe { bindings::irq_request(irq, Some(trampoline::<T>), data, name.as_ptr()) })?;
    Ok(Registration { irq, data })
}

impl Registration {
    pub fn irq(&self) -> u32 {
        self.irq
    }
}

impl Drop for Registration {
    fn drop(&mut self) {
        // SAFETY: this registration installed the handler on irq.
        unsafe { bindings::irq_free(self.irq, self.data) }
    }
}

/// An IRQ that a device raises by writing a message (PCI MSI and MSI-X).
pub struct Msi {
    irq: u32,
}

impl Msi {
    /// ENODEV where the architecture has no message-signalled interrupts.
    pub fn alloc() -> Result<Self> {
        // SAFETY: takes no arguments.
        let irq = unsafe { bindings::msi_irq_alloc() };
        from_c(irq)?;
        Ok(Self { irq: irq as u32 })
    }

    pub fn irq(&self) -> u32 {
        self.irq
    }

    /// The address and data that the device writes to raise it.
    pub fn message(&self) -> (u64, u32) {
        let (mut address, mut data) = (0u64, 0u32);
        // SAFETY: both pointers are to locals; irq came from msi_irq_alloc().
        let ret = unsafe { bindings::msi_irq_message(self.irq, &mut address, &mut data) };
        debug_assert!(ret == 0);
        (address, data)
    }
}

impl Drop for Msi {
    fn drop(&mut self) {
        // SAFETY: the IRQ came from msi_irq_alloc() and is given back once.
        unsafe { bindings::msi_irq_free(self.irq) }
    }
}
