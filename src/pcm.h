#pragma once
#include <stddef.h>
#include <stdint.h>
static inline int pcm_level(int16_t x)
{
    return x < 0 ? -(int)x : x;
}
/* Both ASP inputs feed the same DAC. Apply 6 dB headroom to each. */
static inline int audio_playback_process(int16_t *pcm, size_t frames)
{
    int peak = 0;
    for (size_t i=0; i<frames*2; ++i) {
        int p = pcm_level(pcm[i]);
        if (p > peak) peak = p;
        pcm[i] /= 2;
    }
    return peak;
}
static inline void audio_capture_process(int16_t *pcm, size_t frames, int right, int peaks[2])
{
    for (size_t i=0; i<frames; ++i) {
        for (size_t c=0; c<2; ++c) {
            int p = pcm_level(pcm[2*i+c]);
            if (p > peaks[c]) peaks[c] = p;
        }
        if (right) pcm[2*i] = pcm[2*i+1];
    }
}
