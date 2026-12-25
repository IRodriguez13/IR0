// SPDX-License-Identifier: GPL-3.0-only
//! User memory a call names inside its arguments (Linux uaccess), as a
//! socket option's struct holds a pointer to more.

use crate::bindings;
use crate::errno::{from_c, Result};

/// Fill `dst` from user address `src`: EFAULT when not all of it is
/// readable user memory.
pub fn copy_from_user(dst: &mut [u8], src: u64) -> Result {
    // SAFETY: dst is valid for writes of its length; copy_from_user()
    // checks the user range and returns -EFAULT on a fault.
    from_c(unsafe {
        bindings::copy_from_user(dst.as_mut_ptr().cast(), src as usize as *const _, dst.len())
    })
}
