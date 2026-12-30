#pragma once
#include <stddef.h>
#include <stdint.h>
static inline int pcm_level(int16_t sample) { return sample < 0 ? -(int)sample : sample; }
/* Both ASP inputs feed the same DAC. Apply 6 dB headroom to each. */
static inline int audio_playback_process(int16_t *pcm, size_t frames)
{
    int peak = 0;
    for (size_t sample_index = 0; sample_index < frames * 2; ++sample_index) {
        int magnitude = pcm_level(pcm[sample_index]);
        if (magnitude > peak)
            peak = magnitude;
        pcm[sample_index] /= 2;
    }
    return peak;
}
static inline void audio_capture_process(int16_t *pcm, size_t frames, int use_right_channel,
                                         int peaks[2])
{
    for (size_t frame_index = 0; frame_index < frames; ++frame_index) {
        for (size_t channel = 0; channel < 2; ++channel) {
            int magnitude = pcm_level(pcm[2 * frame_index + channel]);
            if (magnitude > peaks[channel])
                peaks[channel] = magnitude;
        }
        if (use_right_channel)
            pcm[2 * frame_index] = pcm[2 * frame_index + 1];
    }
}
