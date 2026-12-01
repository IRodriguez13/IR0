/* SPDX-License-Identifier: GPL-3.0-only */
/**
 * IR0 Kernel — Core system software
 * Copyright (C) 2025  Iván Rodriguez
 *
 * This file is part of the IR0 Operating System.
 * Distributed under the terms of the GNU General Public License v3.0.
 * See the LICENSE file in the project root for full license information.
 *
 * File: sound_blaster.h
 * Description: IR0 kernel source/header file
 */

#ifndef SOUND_BLASTER_H
#define SOUND_BLASTER_H

#include <stdint.h>
#include <stdbool.h>

#define SB16_MIXER_MASTER_VOL 0x22

typedef enum
{
	SB16_FORMAT_8BIT_MONO = 0,
	SB16_FORMAT_8BIT_STEREO = 1,
	SB16_FORMAT_16BIT_MONO = 2,
	SB16_FORMAT_16BIT_STEREO = 3
} sb16_format_t;

typedef struct
{
	uint8_t *data;
	uint32_t size;
	uint32_t sample_rate;
	uint8_t channels;
	uint8_t bits_per_sample;
	sb16_format_t format;
	bool is_playing;
} sb16_sample_t;

// Sound Blaster 16 I/O Ports
#define SB16_BASE_PORT          0x220
#define SB16_MIXER_PORT         (SB16_BASE_PORT + 0x04)
#define SB16_MIXER_DATA         (SB16_BASE_PORT + 0x05)
#define SB16_RESET_PORT         (SB16_BASE_PORT + 0x06)
#define SB16_READ_DATA          (SB16_BASE_PORT + 0x0A)
#define SB16_WRITE_DATA         (SB16_BASE_PORT + 0x0C)
#define SB16_READ_STATUS        (SB16_BASE_PORT + 0x0E)
#define SB16_ACK_16BIT          (SB16_BASE_PORT + 0x0F)

// DSP Status bits
#define SB16_DSP_BUSY           0x80
#define SB16_DSP_READY          0xAA

// DSP Timeouts and delays
#define SB16_DSP_TIMEOUT        1000

// Mixer values
#define SB16_MIXER_VOL_MEDIUM   0x88

// DMA Channels
#define SB16_DMA_8BIT           1
#define SB16_DMA_16BIT          5

// IRQ
#define SB16_IRQ                5

// Mixer registers
#define SB16_MIXER_IRQ_SEL      0x80
#define SB16_MIXER_DMA_SEL      0x81
#define SB16_MIXER_IRQ5_BIT     0x02
#define SB16_MIXER_DMA1_8BIT_BIT 0x02
#define SB16_MIXER_PCM_VOL      0x04
#define SB16_MIXER_CD_VOL       0x28
#define SB16_MIXER_LINE_VOL     0x2E
#define SB16_MIXER_MIC_VOL      0x0A

// DSP Commands
#define SB16_DSP_SET_TIME_CONST 0x40
#define SB16_DSP_SET_SAMPLE_RATE 0x41
#define SB16_DSP_SPEAKER_ON     0xD1
#define SB16_DSP_SPEAKER_OFF    0xD3
#define SB16_DSP_PLAY_8BIT      0x14
#define SB16_DSP_PLAY_16BIT     0xB0
#define SB16_DSP_PAUSE_8BIT     0xD0
#define SB16_DSP_PAUSE_16BIT    0xD5
#define SB16_DSP_RESUME_8BIT    0xD4
#define SB16_DSP_RESUME_16BIT   0xD6
#define SB16_DSP_GET_VERSION    0xE1

// Sound Blaster state
typedef struct {
    bool initialized;
    bool speaker_enabled;
    uint8_t master_volume;
    uint8_t pcm_volume;
    uint16_t dsp_version;
    uint32_t current_sample_rate;
    sb16_format_t current_format;
    sb16_sample_t *current_sample;
} sb16_state_t;

#endif // SOUND_BLASTER_H
