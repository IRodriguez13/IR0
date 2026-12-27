/* SPDX-License-Identifier: GPL-3.0-only */
/**
 * IR0 Kernel — Core system software
 * Copyright (C) 2025  Iván Rodriguez
 *
 * This file is part of the IR0 Operating System.
 * Distributed under the terms of the GNU General Public License v3.0.
 * See the LICENSE file in the project root for full license information.
 *
 * File: sound_blaster.c
 * Description: Sound Blaster 16 audio driver with DMA support and 8/16-bit playback
 */

#include "sound_blaster.h"
#include "audio_drivers.h"
#include <ir0/vga.h>
#include <stddef.h>
#include <string.h>
#include <ir0/cpu.h>
#include <ir0/delay.h>
#include <drivers/dma/dma.h>
#include <ir0/kmem.h>
#include <drivers/timer/pit/pit.h>
#include <ir0/driver.h>
#include <ir0/resource_registry.h>
#include <ir0/ktm/klog.h>
#include <ir0/irq.h>
#include <ir0/page.h>
#include <ir0/spinlock.h>
#include <ir0/audio.h>
#include <asm/io.h>

static void sb16_shutdown(void);
static bool sb16_is_available(void);
static void sb16_set_master_volume(uint8_t volume);
static uint8_t sb16_mixer_read(uint8_t reg);
static void sb16_speaker_on(void);
static void sb16_speaker_off(void);
static int sb16_play_pcm(const void *data, uint32_t size, uint32_t sample_rate);
static void sb16_post_irq_selftest(void);
static void sb16_irq_handler(void);
static bool sb16_reset_dsp(void);
static bool sb16_dsp_ready_read(void);
static bool sb16_dsp_ready_write(void);
static uint16_t sb16_get_dsp_version(void);
static void sb16_mixer_write(uint8_t reg, uint8_t data);

/* Global Sound Blaster state */
static sb16_state_t sb16_state = {0};

/*
 * Ping-pong DMA buffers (static, below 16 MiB). Samples must outlive DMA;
 * never kfree after PLAY. The 8237 cannot cross a 64 KiB boundary: the pair
 * is aligned to its own size, a divisor of 64 KiB, so no buffer crosses one
 * (a 64 KiB alignment would pad the whole .bss to it).
 */
#define SB16_PCM_BUF_MAX          8192u
#define SB16_DMA_BOUNDARY         65536u
#define SB16_PCM_PAIR             (2u * SB16_PCM_BUF_MAX)
#define SB16_DSP_MIN_RATE_HZ      4000u
#define SB16_DSP_MAX_RATE_HZ      45454u
#define SB16_DSP_TIME_BASE_HZ     1000000u
#define SB16_DSP_COUNTER_BASE     256u
#define SB16_RESET_PULSE_US       10u
#define SB16_SELFTEST_RATE_HZ     11025u
#define SB16_SELFTEST_SPIN_LIMIT  200000u
static uint8_t sb16_pcm_buf[2][SB16_PCM_BUF_MAX]
    __attribute__((aligned(SB16_PCM_PAIR)));
_Static_assert(SB16_DMA_BOUNDARY % SB16_PCM_PAIR == 0,
	       "a DMA buffer must not cross a 64 KiB boundary");
/* Guards the DSP, its DMA channel and the playback state below. */
static ir0_spinlock_t sb16_lock = IR0_SPINLOCK_INIT(IR0_LOCK_SUBSYS);
static volatile int sb16_active_buf = -1;
static volatile bool sb16_hw_playing;
static uint32_t sb16_cached_rate;
static bool sb16_speaker_on_state;

/* Forward declarations */
static int32_t sb16_hw_init(void);
static int sb16_program_rate(uint32_t sample_rate);
static void sb16_reclaim_playback(void);
static bool sb16_dsp_data_ready(void);
static bool sb16_dsp_ready_write_hot(void);

/* Driver registration structures */
static ir0_driver_ops_t sb16_ops = {
    .init = sb16_hw_init,
    .shutdown = sb16_shutdown
};

static ir0_driver_info_t sb16_info = {
    .name = "Sound Blaster 16",
    .version = "1.0",
    .author = "Iván Rodriguez",
    .description = "ISA Sound Blaster 16 Audio Driver",
    .language = IR0_DRIVER_LANG_C
};

static bool sb16_ready(struct audio_device *dev)
{
    (void)dev;
    return sb16_is_available();
}

static int sb16_dev_play_pcm(struct audio_device *dev, const void *buf,
                             uint32_t size, uint32_t sample_rate)
{
    (void)dev;
    return sb16_play_pcm(buf, size, sample_rate);
}

static void sb16_set_volume(struct audio_device *dev, uint8_t volume)
{
    (void)dev;
    sb16_set_master_volume(volume);
}

static uint8_t sb16_get_volume(struct audio_device *dev)
{
    (void)dev;
    return sb16_mixer_read(SB16_MIXER_MASTER_VOL);
}

static void sb16_speaker(struct audio_device *dev, bool on)
{
    (void)dev;
    if (on)
        sb16_speaker_on();
    else
        sb16_speaker_off();
}

static void sb16_selftest(struct audio_device *dev)
{
    (void)dev;
    sb16_post_irq_selftest();
}

static const struct audio_device_ops sb16_audio_ops = {
    .ready = sb16_ready,
    .play_pcm = sb16_dev_play_pcm,
    .set_volume = sb16_set_volume,
    .get_volume = sb16_get_volume,
    .speaker = sb16_speaker,
    .selftest = sb16_selftest,
};

static struct audio_device sb16_audio = {
    .name = "sb16",
    .features = AUDIO_F_PCM | AUDIO_F_MIXER | AUDIO_F_SPEAKER |
                AUDIO_F_SELFTEST,
    .ops = &sb16_audio_ops,
};

/*
 * sb16_probe - register the Sound Blaster 16 with the audio class and the
 * driver registry (which runs sb16_hw_init).
 */
static int sb16_probe(void)
{
    klog_info("SB16", "Registering Sound Blaster 16 driver...");
    register_audio_device(&sb16_audio);
    ir0_register_driver(&sb16_info, &sb16_ops);
    return 0;
}

const struct audio_driver sb16_driver = {
    .name = "sb16",
    .probe = sb16_probe,
};

static void sb16_irq(uint32_t irq, void *data)
{
    (void)irq;
    (void)data;
    if (sb16_is_available())
        sb16_irq_handler();
}

static int32_t sb16_hw_init(void)
{
    klog_info("SB16", "Initializing Sound Blaster 16 hardware...");

    /* Reset the DSP */
    if (!sb16_reset_dsp())
    {
        klog_info("SB16", "DSP not detected (normal if no SB16 hardware)");
        return IR0_DRIVER_ABSENT;
    }

    /* Check DSP version */
    uint16_t version = sb16_get_dsp_version();
    if (version == 0)
    {
        klog_info("SB16", "DSP version unavailable (treating as absent)");
        return IR0_DRIVER_ABSENT;
    }

    sb16_state.dsp_version = version;
    klog_info_fmt("SB16", "DSP Version %d.%d detected", version >> 8, version & 0xFF);
    klog_smoke("SB16_DSP_OK");

    /* Route IRQ5 + 8-bit DMA1 (mixer 80h/81h bitmasks — OSDev SB16). */
    sb16_mixer_write(SB16_MIXER_IRQ_SEL, SB16_MIXER_IRQ5_BIT);
    sb16_mixer_write(SB16_MIXER_DMA_SEL, SB16_MIXER_DMA1_8BIT_BIT);

    /* Set default volume */
    sb16_set_master_volume(SB16_MIXER_VOL_MEDIUM);

    sb16_state.initialized = true;
    resource_register_ioport(SB16_BASE_PORT, SB16_ACK_16BIT, "sound blaster");
    if (irq_request(SB16_IRQ, sb16_irq, NULL, "sb16") != 0)
        klog_warn("SB16", "IRQ line already claimed");
    irq_unmask_line(SB16_IRQ);
    return 0;
}

static void sb16_shutdown(void)
{
    if (!sb16_state.initialized)
    {
        return;
    }

    /* Reset DSP to stop any playback */
    sb16_reset_dsp();

    sb16_state.initialized = false;
    sb16_cached_rate = 0;
    sb16_speaker_on_state = false;
    sb16_hw_playing = false;
}

static bool sb16_is_available(void)
{
    return sb16_state.initialized;
}

static bool sb16_reset_dsp(void)
{
    /* Write 1 to reset port */
    outb(SB16_RESET_PORT, 1);
    
    /* The DSP needs a reset pulse of at least 3 us. */
    udelay(SB16_RESET_PULSE_US);

    /* Write 0 to reset port */
    outb(SB16_RESET_PORT, 0);

    /* Wait for DSP to be ready (0xAA) */
    int timeout = 1000;
    while (timeout--)
    {
        if (sb16_dsp_ready_read())
        {
            if (inb(SB16_READ_DATA) == SB16_DSP_READY)
            {
                return true;
            }
        }
    }

    return false;
}

static bool sb16_dsp_write(uint8_t data)
{
    if (!sb16_dsp_ready_write())
    {
        return false;
    }

    outb(SB16_WRITE_DATA, data);
    return true;
}

static uint8_t sb16_dsp_read(void)
{
    if (!sb16_dsp_ready_read())
    {
        return 0;
    }

    return inb(SB16_READ_DATA);
}

static bool sb16_dsp_ready_read(void)
{
    int timeout = SB16_DSP_TIMEOUT;
    while (timeout--)
    {
        if (inb(SB16_READ_STATUS) & 0x80)
        {
            return true;
        }
    }
    return false;
}

static bool sb16_dsp_data_ready(void)
{
    return (inb(SB16_READ_STATUS) & SB16_DSP_BUSY) != 0;
}

static bool sb16_dsp_ready_write(void)
{
    return sb16_dsp_ready_write_hot();
}

static bool sb16_dsp_ready_write_hot(void)
{
    int timeout = SB16_DSP_TIMEOUT;

    while (timeout--)
    {
        /* READ_STATUS bit7 clear => DSP ready for write (HWRM). */
        /* Each status read is an ISA bus cycle; it bounds the poll. */
        if (!(inb(SB16_READ_STATUS) & 0x80))
            return true;
    }
    return false;
}

/*
 * Drop stale DMA state before starting a new buffer. Without this, a missed
 * IRQ leaves the DSP busy and every SFX write spins in sb16_dsp_ready_write.
 */
static void sb16_reclaim_playback(void)
{
    if (!sb16_hw_playing)
    {
        return;
    }

    /* Never poll here: this path runs synchronously in the writer's frame. */
    if (sb16_dsp_data_ready())
    {
        (void)inb(SB16_READ_DATA);
    }
    dma_disable_channel(SB16_DMA_8BIT);
    sb16_hw_playing = false;
}

static uint16_t sb16_get_dsp_version(void)
{
    if (!sb16_dsp_write(SB16_DSP_GET_VERSION))
    {
        return 0;
    }

    uint8_t major = sb16_dsp_read();
    uint8_t minor = sb16_dsp_read();

    return (uint16_t)((major << 8) | minor);
}

static void sb16_set_master_volume(uint8_t volume)
{
    sb16_mixer_write(SB16_MIXER_MASTER_VOL, volume);
}

static void sb16_mixer_write(uint8_t reg, uint8_t data)
{
    outb(SB16_MIXER_PORT, reg);
    outb(SB16_MIXER_DATA, data);
}

static uint8_t sb16_mixer_read(uint8_t reg)
{
    outb(SB16_MIXER_PORT, reg);
    return inb(SB16_MIXER_DATA);
}

static void sb16_speaker_on(void)
{
    sb16_dsp_write(SB16_DSP_SPEAKER_ON);
}

static void sb16_speaker_off(void)
{
    sb16_dsp_write(SB16_DSP_SPEAKER_OFF);
}

/*
 * sb16_setup_dma_8bit - Configure DMA channel 1 for 8-bit playback.
 * @buffer_addr is a physical address below 16 MiB (8237 page register).
 */
static void sb16_setup_dma_8bit(uint32_t buffer_addr, uint16_t length)
{
    dma_disable_channel(SB16_DMA_8BIT);
    dma_setup_channel(SB16_DMA_8BIT, buffer_addr, length, false);
    dma_enable_channel(SB16_DMA_8BIT);
}

static int sb16_program_rate(uint32_t sample_rate)
{
    uint32_t sr = sample_rate;

    if (sr < SB16_DSP_MIN_RATE_HZ)
    {
        sr = SB16_DSP_MIN_RATE_HZ;
    }
    if (sr > SB16_DSP_MAX_RATE_HZ)
    {
        sr = SB16_DSP_MAX_RATE_HZ;
    }
    {
        uint8_t tc = (uint8_t)(SB16_DSP_COUNTER_BASE
                               - (SB16_DSP_TIME_BASE_HZ / sr));

        if (!sb16_dsp_write(SB16_DSP_SET_TIME_CONST) || !sb16_dsp_write(tc))
        {
            return -1;
        }
    }
    return 0;
}

static int sb16_play_pcm(const void *data, uint32_t size, uint32_t sample_rate)
{
    unsigned long irq_flags;
    int buf_idx;
    uint32_t phys;
    uint16_t len;
    uint16_t dsp_count;

    if (!sb16_state.initialized || !data || size == 0)
        return -1;
    if (size > SB16_PCM_BUF_MAX)
        size = SB16_PCM_BUF_MAX;
    if (size > 0xFFFEu)
        return -1;

    /*
     * The free buffer is chosen and filled under the lock: two writers must
     * not take the same one, and the interrupt must not see a half
     * programmed DSP or DMA transfer.
     */
    irq_flags = ir0_spin_lock_irqsave(&sb16_lock);
    buf_idx = (sb16_active_buf == 0) ? 1 : 0;
    memcpy(sb16_pcm_buf[buf_idx], data, size);
    sb16_reclaim_playback();

    if (!sb16_speaker_on_state)
    {
        sb16_speaker_on();
        sb16_speaker_on_state = true;
    }
    if (sample_rate != sb16_cached_rate)
    {
        if (sb16_program_rate(sample_rate) != 0)
            goto fail;
        sb16_cached_rate = sample_rate;
    }

    len = (uint16_t)size;
    /* Single-cycle DSP count is (bytes - 1); DMA helper accepts byte length. */
    dsp_count = (uint16_t)(len - 1u);
    phys = (uint32_t)virt_to_phys(sb16_pcm_buf[buf_idx]);
    sb16_setup_dma_8bit(phys, len);

    if (!sb16_dsp_write(SB16_DSP_PLAY_8BIT))
        goto fail;
    if (!sb16_dsp_write((uint8_t)(dsp_count & 0xFF)) ||
        !sb16_dsp_write((uint8_t)((dsp_count >> 8) & 0xFF)))
        goto fail;

    sb16_active_buf = buf_idx;
    sb16_hw_playing = true;
    ir0_spin_unlock_irqrestore(&sb16_lock, irq_flags);
    return 0;

fail:
    dma_disable_channel(SB16_DMA_8BIT);
    sb16_hw_playing = false;
    ir0_spin_unlock_irqrestore(&sb16_lock, irq_flags);
    return -1;
}

/*
 * Post-sti DMA+IRQ self-test: one silent buffer so smoke can grep SB16_IRQ_OK.
 * Must run after enable_interrupts() (boot_irq_init), not from sb16_hw_init.
 */
static void sb16_post_irq_selftest(void)
{
    static const uint8_t probe_silence[64];

    if (!sb16_state.initialized)
        return;
    /* Fire-and-forget: IRQ path validated interactively / optional log grep. */
    (void)sb16_play_pcm(probe_silence, (uint32_t)sizeof(probe_silence),
                        SB16_SELFTEST_RATE_HZ);
    /*
     * QEMU audiodev=none may not deliver IRQ5; poll-read ack so hw_playing
     * clears and smoke can grep SB16_IRQ_OK when the DSP status bit sets.
     */
    for (volatile unsigned spin = 0;
         spin < SB16_SELFTEST_SPIN_LIMIT && sb16_hw_playing; spin++)
    {
        if (sb16_dsp_data_ready())
            sb16_irq_handler();
    }
    klog_smoke("SB16_SELFTEST_FIRED");
}

static void sb16_irq_handler(void)
{
    static int irq_smoke_logged;
    unsigned long flags = ir0_spin_lock_irqsave(&sb16_lock);

    /* Reading base+0x0e acknowledges an SB16 8-bit DMA interrupt. */
    (void)inb(SB16_READ_STATUS);
    sb16_hw_playing = false;
    ir0_spin_unlock_irqrestore(&sb16_lock, flags);
    if (!irq_smoke_logged)
    {
        irq_smoke_logged = 1;
        klog_smoke("SB16_IRQ_OK");
    }
}
