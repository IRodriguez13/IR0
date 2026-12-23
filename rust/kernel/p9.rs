// SPDX-License-Identifier: GPL-3.0-only
//! The 9P2000.L client (drivers/virtio/virtio_9p.c), for its transport.

use crate::bindings;
use crate::errno::{from_c, Result};

/// The transport is up: agree on the protocol and attach the share root.
pub fn client_start() -> Result {
    // SAFETY: takes no arguments; it calls back into virtio_9p_exchange.
    from_c(unsafe { bindings::virtio_9p_start() })
}
