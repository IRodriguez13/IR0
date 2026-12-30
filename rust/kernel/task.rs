// SPDX-License-Identifier: GPL-3.0-only
//! Processes and kernel threads (`<ir0/process.h>`, `<ir0/cred.h>`).

use core::ffi::CStr;

use crate::bindings;
use crate::errno::{Result, ENOMEM};

/// The caller's process, as itself sees it (getpid(2)).
pub fn current_pid() -> i32 {
    // SAFETY: a system call's context, as every caller here is.
    unsafe { bindings::ir0_current_pid() }
}

/// The user and the group that the caller makes files as.
pub fn fs_ids() -> (u32, u32) {
    // SAFETY: the credentials of the caller, which are never NULL.
    let cred = unsafe { &*bindings::ir0_current_cred() };
    (cred.euid as u32, cred.egid as u32)
}

pub fn umask() -> u32 {
    // SAFETY: as above.
    unsafe { (*bindings::ir0_current_cred()).umask as u32 }
}

/// The CPUs this kernel may have; ids are below it.
pub const NR_CPUS: usize = bindings::NR_CPUS as usize;

/// The CPU this runs on. The kernel is not preempted: it stays until the
/// caller sleeps.
pub fn cpu_id() -> usize {
    // SAFETY: reads this CPU's own area.
    unsafe { bindings::ir0_rust_cpu_id() as usize }
}

/// Start a kernel thread that runs `entry`, which must not return.
pub fn spawn_kernel(name: &'static CStr, entry: extern "C" fn()) -> Result {
    // SAFETY: a function that lives for ever and a NUL-terminated name.
    if unsafe { bindings::spawn_kernel(Some(entry), name.as_ptr()) } <= 0 {
        return Err(ENOMEM);
    }
    Ok(())
}
