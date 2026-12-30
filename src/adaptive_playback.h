#pragma once

#include <stdbool.h>
#include <stdint.h>

/* Units are stereo frames. The producer and consumer run in the USB thread. */
#define PLAYBACK_CAPACITY 512
#define PLAYBACK_TARGET 144

struct adaptive_playback {
	int16_t pcm[PLAYBACK_CAPACITY][2];
	unsigned head;
	unsigned level;
	unsigned phase;
	int filtered_error;
	bool primed;
};

void playback_reset(struct adaptive_playback *playback);
/* False indicates an overrun. The latest complete packet is retained. */
bool playback_push(struct adaptive_playback *playback, const int16_t *pcm, unsigned frames);
/* Always fills the DMA block. False indicates a running stream underrun. */
bool playback_render(struct adaptive_playback *playback, int16_t *output_pcm, unsigned frames);
