// SPDX-License-Identifier: GPL-3.0-only
//! Data that more than one task uses, inside the lock that protects it.

use core::cell::UnsafeCell;
use core::marker::PhantomData;
use core::ops::{Deref, DerefMut};
use core::ptr::null_mut;

use crate::bindings;

/// `<ir0/mutex.h>` around the data: the only way to it is the guard. Task
/// context only, as in C, and not recursive.
pub struct Mutex<T> {
    raw: UnsafeCell<bindings::mutex>,
    data: UnsafeCell<T>,
}

// SAFETY: the C mutex lets one task at a time reach data, from any CPU.
unsafe impl<T: Send> Sync for Mutex<T> {}

/// The mutex is held while this lives.
pub struct Guard<'a, T> {
    lock: &'a Mutex<T>,
    /// The task that locked is the one that unlocks: not Send.
    task: PhantomData<*mut ()>,
}

impl<T> Mutex<T> {
    /// MUTEX_INIT. A C field that changes stops this from compiling.
    pub const fn new(data: T) -> Self {
        Self {
            raw: UnsafeCell::new(bindings::mutex {
                owner: bindings::atomic64_t { counter: 0 },
                wait: bindings::wait_queue_head {
                    lock: bindings::ir0_spinlock {
                        level: bindings::ir0_lock_level_IR0_LOCK_WAITQUEUE,
                        next: bindings::atomic_t { counter: 0 },
                        owner: bindings::atomic_t { counter: 0 },
                    },
                    head: null_mut(),
                },
            }),
            data: UnsafeCell::new(data),
        }
    }

    /// Sleep until the mutex is ours.
    pub fn lock(&self) -> Guard<'_, T> {
        // SAFETY: raw is an initialized mutex that does not move while borrowed.
        unsafe { bindings::mutex_lock(self.raw.get()) };
        self.guard()
    }

    /// None when another task holds it. Never sleeps.
    pub fn try_lock(&self) -> Option<Guard<'_, T>> {
        // SAFETY: as in lock().
        let ours = unsafe { bindings::mutex_trylock(self.raw.get()) } != 0;
        ours.then(|| self.guard())
    }

    fn guard(&self) -> Guard<'_, T> {
        Guard {
            lock: self,
            task: PhantomData,
        }
    }
}

impl<T> Deref for Guard<'_, T> {
    type Target = T;

    fn deref(&self) -> &T {
        // SAFETY: the guard holds the mutex; nobody else reaches data.
        unsafe { &*self.lock.data.get() }
    }
}

impl<T> DerefMut for Guard<'_, T> {
    fn deref_mut(&mut self) -> &mut T {
        // SAFETY: as in deref(), and the guard is borrowed mutably.
        unsafe { &mut *self.lock.data.get() }
    }
}

impl<T> Drop for Guard<'_, T> {
    fn drop(&mut self) {
        // SAFETY: this task locked it, and the guard goes only once.
        unsafe { bindings::mutex_unlock(self.lock.raw.get()) }
    }
}
