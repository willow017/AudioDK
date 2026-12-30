#pragma once

#include <stdbool.h>
#include <stdint.h>

/*
 * Initialize CS47L63 codec.
 */
int dk_codec_init(void);

/*
 * Notify codec when audio streaming starts.
 */
void dk_stream_started(void);
void dk_codec_paths(bool playback, bool capture);
void dk_codec_shutdown(void);

/* Nonblocking requests. Only the system workqueue accesses SPI at runtime. */
void dk_mic_stream(bool active);
void dk_mic_mute(bool muted);
void dk_mic_suspend(bool suspended);
bool dk_mic_accept_block(void);
bool dk_mic_ready(void);

/*
 * Update headphone output volume and mute state.
 *
 * volume:
 *   0   = -64 dB
 *   72  = -28 dB
 *   98  = -15 dB
 *   128 =   0 dB
 *
 * mute:
 *   true  = muted
 *   false = unmuted
 *
 * Must be called from thread context.
 */
int dk_codec_output_set(uint8_t volume, bool mute);
