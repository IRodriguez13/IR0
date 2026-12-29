// SPDX-License-Identifier: GPL-3.0-only
//! The buffers of a read or a write (`<ir0/uio.h>` struct iov_iter).

use crate::bindings;
use crate::errno::{Result, EFAULT};

/// What is left of them; copying moves it on.
pub struct Iter<'a>(&'a mut bindings::iov_iter);

impl Iter<'_> {
    /// # Safety
    ///
    /// `raw` is an iterator that nobody else uses while this lives.
    pub(crate) unsafe fn from_raw(raw: *mut bindings::iov_iter) -> Self {
        // SAFETY: by the contract of this function.
        Self(unsafe { &mut *raw })
    }

    pub fn len(&self) -> usize {
        self.0.count
    }

    pub fn is_empty(&self) -> bool {
        self.len() == 0
    }

    /// The address of the program's buffer, when there is one and it is the
    /// program's: for a driver that copies by address. Moves nothing on.
    pub fn user_buffer(&self) -> Option<u64> {
        if self.0.kernel != 0 || self.0.nr_segs != 1 {
            return None;
        }
        // SAFETY: nr_segs says that there is one, alive with the iterator.
        let base = unsafe { (*self.0.iov).iov_base };
        Some(base as usize as u64 + self.0.iov_offset as u64)
    }

    /// Fill `to` from the caller's buffers: EFAULT unless all of it came.
    pub fn read(&mut self, to: &mut [u8]) -> Result {
        // SAFETY: `to` is valid for writes of its length; C checks the user
        // memory.
        let n = unsafe { bindings::copy_from_iter(to.as_mut_ptr().cast(), to.len(), self.0) };
        if n == to.len() { Ok(()) } else { Err(EFAULT) }
    }

    /// Copy `from` to the caller's buffers. Returns how much went, short of
    /// it only at a fault or at their end.
    pub fn write(&mut self, from: &[u8]) -> usize {
        // SAFETY: `from` is valid for reads; C checks the user memory.
        unsafe { bindings::copy_to_iter(from.as_ptr().cast(), from.len(), self.0) }
    }
}
