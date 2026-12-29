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

/// Write `src` to user address `dst`: EFAULT when not all of it is writable
/// user memory.
pub fn copy_to_user(dst: u64, src: &[u8]) -> Result {
    // SAFETY: src is valid for reads of its length; copy_to_user() checks the
    // user range and returns -EFAULT on a fault.
    from_c(unsafe { bindings::copy_to_user(dst as usize as *mut _, src.as_ptr().cast(), src.len()) })
}

/// A struct of the user ABI as C lays it out.
///
/// # Safety
///
/// Every bit pattern is a value of the type, and it has no pointer that
/// Rust follows.
pub unsafe trait Abi: Copy {
    /// All zeros, the padding too: no kernel memory leaves with it.
    fn zeroed() -> Self {
        // SAFETY: all zeros is a value, by the contract of the trait.
        unsafe { core::mem::zeroed() }
    }
}

// SAFETY: plain integers.
unsafe impl Abi for i32 {}
// SAFETY: as above.
unsafe impl Abi for u32 {}
// SAFETY: as above.
unsafe impl Abi for i64 {}
// SAFETY: as above.
unsafe impl Abi for u64 {}

/// The T at user address `from`.
pub fn read<T: Abi>(from: u64) -> Result<T> {
    let mut value = T::zeroed();
    // SAFETY: the bytes of a T, any of which make a value.
    let bytes = unsafe {
        core::slice::from_raw_parts_mut((&mut value as *mut T).cast::<u8>(), size_of::<T>())
    };
    copy_from_user(bytes, from)?;
    Ok(value)
}

/// `value` to user address `to`.
pub fn write<T: Abi>(to: u64, value: &T) -> Result {
    // SAFETY: the bytes of a T that began as zeros (Abi::zeroed()) or came
    // from the user.
    copy_to_user(to, unsafe {
        core::slice::from_raw_parts((value as *const T).cast::<u8>(), size_of::<T>())
    })
}
