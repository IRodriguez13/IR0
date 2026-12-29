// SPDX-License-Identifier: GPL-3.0-only
//! `<ir0/timer.h>`: call a driver at some time, from interrupt context.

use core::cell::UnsafeCell;
use core::ptr::null_mut;

use crate::bindings;

/// What a Timer calls.
pub trait Expire: Sync + 'static {
    /// The timer of this object is due. Interrupt context; it may arm it again.
    fn expired(&'static self);
    /// The timer that is inside this object.
    fn timer(&'static self) -> &'static Timer<Self>
    where
        Self: Sized;
}

/// A timer inside the object that it calls. The object lives for ever.
#[repr(C)]
pub struct Timer<T: Expire> {
    raw: UnsafeCell<bindings::timer_list>,
    owner: UnsafeCell<Option<&'static T>>,
}

// SAFETY: C orders the changes of raw with its own lock, and owner only ever
// gets one value.
unsafe impl<T: Expire> Sync for Timer<T> {}
// SAFETY: a timer that was not armed yet is plain data.
unsafe impl<T: Expire> Send for Timer<T> {}

impl<T: Expire> Timer<T> {
    pub const fn new() -> Self {
        Self {
            raw: UnsafeCell::new(bindings::timer_list {
                next: null_mut(),
                pprev: null_mut(),
                expires: 0,
                function: Some(run::<T>),
            }),
            owner: UnsafeCell::new(None),
        }
    }

    /// Call owner.expired() at `at` ns of clock::mono_ns(), instead of when
    /// it was to be called before.
    pub fn arm(owner: &'static T, at: u64) {
        let timer = owner.timer();
        // SAFETY: every arm() of this timer writes the same value, the
        // object that holds it; the timer lives for ever.
        unsafe {
            timer.owner.get().write_volatile(Some(owner));
            bindings::mod_timer(timer.raw.get(), at);
        }
    }

    /// Do not call it. A call that already began goes on.
    pub fn cancel(&'static self) {
        // SAFETY: a timer that lives for ever.
        unsafe { bindings::del_timer(self.raw.get()) };
    }
}

extern "C" fn run<T: Expire>(timer: *mut bindings::timer_list) {
    // SAFETY: raw is the first field of a Timer<T> (repr(C)) that arm()
    // gave an owner.
    let owner = unsafe { (*timer.cast::<Timer<T>>()).owner.get().read_volatile() };
    if let Some(owner) = owner {
        owner.expired();
    }
}
