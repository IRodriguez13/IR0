// SPDX-License-Identifier: GPL-3.0-only
//! Data that more than one task uses, inside the lock that protects it.

use core::cell::UnsafeCell;
use core::ffi::c_void;
use core::marker::PhantomData;
use core::ops::{Deref, DerefMut};
use core::ptr::null_mut;

use crate::bindings;
use crate::errno::{from_c, Result, ERESTARTSYS};

/// `<ir0/mutex.h>` around the data: the only way to it is the guard. Task
/// context only, as in C, and not recursive.
pub struct Mutex<T> {
    raw: UnsafeCell<bindings::mutex>,
    data: UnsafeCell<T>,
}

// SAFETY: the C mutex lets one task at a time reach data, from any CPU.
unsafe impl<T: Send> Sync for Mutex<T> {}
// SAFETY: a mutex that nobody holds or waits for, as one that moves is, points
// at nothing; T goes with it.
unsafe impl<T: Send> Send for Mutex<T> {}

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
                    tail: null_mut(),
                    seq: 0,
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

const fn raw_spinlock(level: bindings::ir0_lock_level) -> bindings::ir0_spinlock {
    bindings::ir0_spinlock {
        level,
        next: bindings::atomic_t { counter: 0 },
        owner: bindings::atomic_t { counter: 0 },
    }
}

/// `<ir0/spinlock.h>` around the data, taken with interrupts masked: task
/// and interrupt context share it. Never sleep while holding it.
pub struct SpinLock<T> {
    raw: UnsafeCell<bindings::ir0_spinlock>,
    data: UnsafeCell<T>,
}

// SAFETY: the C lock lets one CPU at a time reach data.
unsafe impl<T: Send> Sync for SpinLock<T> {}

/// The lock is held, and this CPU's interrupts masked, while this lives.
pub struct SpinGuard<'a, T> {
    lock: &'a SpinLock<T>,
    flags: core::ffi::c_ulong,
    /// Unlocked on the CPU that locked: not Send.
    cpu: PhantomData<*mut ()>,
}

impl<T> SpinLock<T> {
    /// A device driver's lock: subsystem level (2b), so it may wake waiters
    /// and allocate while held, and is never taken under them.
    pub const fn new(data: T) -> Self {
        Self {
            raw: UnsafeCell::new(raw_spinlock(bindings::ir0_lock_level_IR0_LOCK_SUBSYS)),
            data: UnsafeCell::new(data),
        }
    }

    /// A lock taken under a subsystem lock (2c), as `<ir0/spinlock.h>`
    /// IR0_LOCK_SUBSYS_INNER: e.g. what a protocol calls with its own lock.
    pub const fn new_inner(data: T) -> Self {
        Self {
            raw: UnsafeCell::new(raw_spinlock(bindings::ir0_lock_level_IR0_LOCK_SUBSYS_INNER)),
            data: UnsafeCell::new(data),
        }
    }

    /// A leaf taken under a 2c lock (2d): nothing is locked while held.
    pub const fn new_leaf(data: T) -> Self {
        Self {
            raw: UnsafeCell::new(raw_spinlock(bindings::ir0_lock_level_IR0_LOCK_SUBSYS_LEAF)),
            data: UnsafeCell::new(data),
        }
    }

    pub fn lock(&self) -> SpinGuard<'_, T> {
        // SAFETY: raw is an initialized lock that does not move while borrowed.
        let flags = unsafe { bindings::ir0_rust_spin_lock_irqsave(self.raw.get()) };
        SpinGuard {
            lock: self,
            flags,
            cpu: PhantomData,
        }
    }
}

impl<T> Deref for SpinGuard<'_, T> {
    type Target = T;

    fn deref(&self) -> &T {
        // SAFETY: the guard holds the lock; nobody else reaches data.
        unsafe { &*self.lock.data.get() }
    }
}

impl<T> DerefMut for SpinGuard<'_, T> {
    fn deref_mut(&mut self) -> &mut T {
        // SAFETY: as in deref(), and the guard is borrowed mutably.
        unsafe { &mut *self.lock.data.get() }
    }
}

impl<T> Drop for SpinGuard<'_, T> {
    fn drop(&mut self) {
        // SAFETY: this CPU locked it with these flags, and drops it once.
        unsafe { bindings::ir0_rust_spin_unlock_irqrestore(self.lock.raw.get(), self.flags) }
    }
}

/// `<ir0/completion.h>`: one side waits, the other signals once, from task
/// or interrupt context. It must not move once used: keep it in a static.
pub struct Completion {
    raw: UnsafeCell<bindings::completion>,
}

// SAFETY: the C completion has its own lock and is made for two sides.
unsafe impl Sync for Completion {}

impl Completion {
    /// COMPLETION_INITIALIZER. A C field that changes stops this compiling.
    pub const fn new() -> Self {
        Self {
            raw: UnsafeCell::new(bindings::completion {
                done: 0,
                wait: bindings::wait_queue_head {
                    lock: raw_spinlock(bindings::ir0_lock_level_IR0_LOCK_WAITQUEUE),
                    head: null_mut(),
                    tail: null_mut(),
                    seq: 0,
                },
            }),
        }
    }

    /// Let one wait through.
    pub fn complete(&self) {
        // SAFETY: raw is an initialized completion that does not move.
        unsafe { bindings::complete(self.raw.get()) }
    }

    /// Forget signals given before; nobody may be waiting.
    pub fn reinit(&self) {
        // SAFETY: as in complete().
        unsafe { bindings::reinit_completion(self.raw.get()) }
    }

    /// Sleep until complete(), at most `timeout_ns`. False: time ran out.
    pub fn wait_timeout(&self, timeout_ns: u64) -> bool {
        // SAFETY: as in complete(); task context, as the C call wants.
        unsafe { bindings::wait_for_completion_timeout(self.raw.get(), timeout_ns) != 0 }
    }

    /// Sleep until complete() or SIGKILL (Err(ERESTARTSYS)).
    pub fn wait_killable(&self) -> Result {
        // SAFETY: as in wait_timeout().
        from_c(unsafe { bindings::wait_for_completion_killable(self.raw.get()) })
    }
}

/// `<ir0/wait.h>`: the tasks that wait for one object to change. It must not
/// move once used: keep it in a static, or in memory that is never freed.
pub struct WaitQueue {
    raw: UnsafeCell<bindings::wait_queue_head_t>,
}

// SAFETY: the C queue has its own lock.
unsafe impl Sync for WaitQueue {}
// SAFETY: as Sync; nobody waits on a queue that still moves.
unsafe impl Send for WaitQueue {}

impl WaitQueue {
    /// WAIT_QUEUE_HEAD_INIT. A C field that changes stops this compiling.
    pub const fn new() -> Self {
        Self {
            raw: UnsafeCell::new(bindings::wait_queue_head {
                lock: raw_spinlock(bindings::ir0_lock_level_IR0_LOCK_WAITQUEUE),
                head: null_mut(),
                tail: null_mut(),
                seq: 0,
            }),
        }
    }

    pub(crate) fn as_raw(&self) -> *mut bindings::wait_queue_head_t {
        self.raw.get()
    }

    /// Sleep until `ready()`, a signal (ERESTARTSYS) or `deadline` in ns of
    /// clock::mono_ns(), u64::MAX for none. False: the time ran out. A
    /// change that ready() looks at must come with a wake().
    pub fn wait<F: FnMut() -> bool>(&self, deadline: u64, ready: F) -> Result<bool> {
        struct Waiter<'a, F> {
            queue: &'a WaitQueue,
            ready: F,
        }
        extern "C" fn look<F: FnMut() -> bool>(arg: *mut c_void, pt: *mut bindings::poll_table) -> i32 {
            // SAFETY: arg is the Waiter below, alive and ours for the wait.
            let w = unsafe { &mut *arg.cast::<Waiter<'_, F>>() };
            // SAFETY: the queue outlives the wait; the file is not looked at.
            unsafe { bindings::ir0_rust_poll_wait(null_mut(), w.queue.as_raw(), pt) };
            (w.ready)() as i32
        }
        let mut waiter = Waiter { queue: self, ready };
        let arg = (&mut waiter as *mut Waiter<'_, F>).cast();
        // SAFETY: look::<F> takes this Waiter, which outlives the call.
        match unsafe { bindings::poll_wait_until(Some(look::<F>), arg, deadline) } {
            0 => Ok(false),
            n if n > 0 => Ok(true),
            _ => Err(ERESTARTSYS),
        }
    }

    /// Let every waiter look again. Any context, under a driver's lock too.
    pub fn wake(&self) {
        // SAFETY: raw is an initialized queue that does not move.
        unsafe { bindings::__wake_up(self.raw.get(), 0) }
    }
}
