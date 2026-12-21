// SPDX-License-Identifier: GPL-3.0-only
//! Linux errno names, taken from the public `<errno.h>`.
//!
//! Drivers return the negative name (`-errno::ENODEV`). The numbers stay in
//! the C header. bindgen emits them as unsigned, so this module casts once.

include!(concat!(env!("OUT_DIR"), "/errno_names.rs"));
