#include "adaptive_playback.h"
#include <string.h>

#define UNITY 65536
#define MAX_TRIM 256

void playback_reset(struct adaptive_playback *playback)
{
	playback->head = 0;
	playback->level = 0;
	playback->phase = 0;
	playback->filtered_error = 0;
	playback->primed = false;
}

bool playback_push(struct adaptive_playback *playback, const int16_t *pcm, unsigned frames)
{
	bool fits = frames <= PLAYBACK_CAPACITY - playback->level;

	if (frames > PLAYBACK_CAPACITY) {
		return false;
	}
	if (!fits) {
		playback_reset(playback);
	}
	unsigned tail = (playback->head + playback->level) % PLAYBACK_CAPACITY;
	unsigned first = PLAYBACK_CAPACITY - tail;

	if (first > frames) {
		first = frames;
	}
	memcpy(playback->pcm[tail], pcm, first * sizeof(playback->pcm[0]));
	if (frames > first) {
		memcpy(playback->pcm, pcm + 2 * first, (frames - first) * sizeof(playback->pcm[0]));
	}
	playback->level += frames;
	return fits;
}

/* Q16 input frames per I2S frame. Low-pass the error over ~16 USB frames.
 * High fill consumes slightly faster, low fill slower. Limit to +/-3906 ppm.
 * Include fractional position so the controller does not hunt by a whole sample.
 */
static unsigned calculate_input_step(struct adaptive_playback *playback)
{
	int error = ((int)playback->level - PLAYBACK_TARGET) * UNITY - (int)playback->phase;

	playback->filtered_error += (error - playback->filtered_error) / 16;
	int trim = playback->filtered_error / (UNITY / 4);

	if (trim > MAX_TRIM) {
		trim = MAX_TRIM;
	} else if (trim < -MAX_TRIM) {
		trim = -MAX_TRIM;
	}
	return UNITY + trim;
}

bool playback_render(struct adaptive_playback *playback, int16_t *output_pcm, unsigned frames)
{
	if (!playback->primed && playback->level < PLAYBACK_TARGET) {
		memset(output_pcm, 0, frames * sizeof(playback->pcm[0]));
		return true;
	}
	playback->primed = true;
	unsigned step = calculate_input_step(playback);

	/* Keep one frame for cross-packet interpolation. */
	if ((playback->phase + frames * step + UNITY - 1) / UNITY >= playback->level) {
		playback_reset(playback);
		memset(output_pcm, 0, frames * sizeof(playback->pcm[0]));
		return false;
	}
	for (unsigned frame_index = 0; frame_index < frames; ++frame_index) {
		const int16_t *current_frame = playback->pcm[playback->head];
		const int16_t *next_frame = playback->pcm[(playback->head + 1) % PLAYBACK_CAPACITY];
		int fraction = (int)playback->phase;

		for (int channel = 0; channel < 2; ++channel) {
			*output_pcm++ = (current_frame[channel] * (UNITY - fraction) +
					next_frame[channel] * fraction) / UNITY;
		}
		playback->phase += step;
		unsigned consumed = playback->phase / UNITY;

		playback->phase %= UNITY;
		playback->head = (playback->head + consumed) % PLAYBACK_CAPACITY;
		playback->level -= consumed;
	}
	return true;
}
