/* SPDX-License-Identifier: GPL-3.0-only */
/*
 * ALSA: /dev/snd, /proc/asound and /sys/class/sound (drivers/sound/core/).
 */

#ifndef _IR0_SOUND_H
#define _IR0_SOUND_H

/* The core, then the cards that are on no bus. 0 or -errno. */
int snd_init(void);

#endif /* _IR0_SOUND_H */
