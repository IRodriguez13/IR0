// SPDX-License-Identifier: GPL-3.0-only
//! The structs of `<sound/asound.h>` that the ALSA core (drivers/sound/core)
//! takes from its users and gives them.

use crate::bindings;
use crate::uaccess::Abi;

pub use bindings::{
    snd_ctl_card_info, snd_ctl_elem_id, snd_ctl_elem_list, snd_pcm_channel_info, snd_pcm_info,
    snd_pcm_status, snd_pcm_sw_params, snd_timer_ginfo, snd_timer_gparams, snd_timer_gstatus,
    snd_timer_id, snd_timer_info, snd_timer_params, snd_timer_read, snd_timer_select,
    snd_timer_status, snd_timer_tread, snd_xferi, timespec, IR0_UTS_RELEASE, O_APPEND, O_NONBLOCK,
};

macro_rules! abi {
    ($($t:ident)*) => {
        $(
            // SAFETY: a C struct of integers, arrays and unions of them, and
            // user addresses that only uaccess functions take.
            unsafe impl Abi for $t {}
        )*
    };
}

abi! {
    snd_ctl_card_info snd_ctl_elem_id snd_ctl_elem_list snd_pcm_channel_info snd_pcm_info
    snd_pcm_status snd_pcm_sw_params snd_timer_ginfo snd_timer_gparams snd_timer_gstatus
    snd_timer_id snd_timer_info snd_timer_params snd_timer_read snd_timer_select
    snd_timer_status snd_timer_tread snd_xferi
}
