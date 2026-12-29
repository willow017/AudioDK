#include "adaptive_playback.h"
#include <string.h>

#define UNITY 65536
#define MAX_TRIM 256

void playback_reset(struct adaptive_playback *p)
{
	p->head = 0;
	p->level = 0;
	p->phase = 0;
	p->filtered_error = 0;
	p->primed = false;
}

bool playback_push(struct adaptive_playback *p, const int16_t *pcm, unsigned frames)
{
	bool fits = frames <= PLAYBACK_CAPACITY - p->level;

	if (frames > PLAYBACK_CAPACITY) {
		return false;
	}
	if (!fits) {
		playback_reset(p);
	}
	unsigned tail = (p->head + p->level) % PLAYBACK_CAPACITY;
	unsigned first = PLAYBACK_CAPACITY - tail;

	if (first > frames) {
		first = frames;
	}
	memcpy(p->pcm[tail], pcm, first * sizeof(p->pcm[0]));
	if (frames > first) {
		memcpy(p->pcm, pcm + 2 * first, (frames - first) * sizeof(p->pcm[0]));
	}
	p->level += frames;
	return fits;
}

/* Q16 input frames per I2S frame. Low-pass the error over ~16 USB frames.
 * High fill consumes slightly faster, low fill slower. Limit to +/-3906 ppm.
 * Include fractional position so the controller does not hunt by a whole sample.
 */
static unsigned input_step(struct adaptive_playback *p)
{
	int error = ((int)p->level - PLAYBACK_TARGET) * UNITY - (int)p->phase;

	p->filtered_error += (error - p->filtered_error) / 16;
	int trim = p->filtered_error / (UNITY / 4);

	if (trim > MAX_TRIM) {
		trim = MAX_TRIM;
	} else if (trim < -MAX_TRIM) {
		trim = -MAX_TRIM;
	}
	return UNITY + trim;
}

bool playback_render(struct adaptive_playback *p, int16_t *out, unsigned frames)
{
	if (!p->primed && p->level < PLAYBACK_TARGET) {
		memset(out, 0, frames * sizeof(p->pcm[0]));
		return true;
	}
	p->primed = true;
	unsigned step = input_step(p);

	/* Keep one frame for cross-packet interpolation. */
	if ((p->phase + frames * step + UNITY - 1) / UNITY >= p->level) {
		playback_reset(p);
		memset(out, 0, frames * sizeof(p->pcm[0]));
		return false;
	}
	for (unsigned i = 0; i < frames; ++i) {
		const int16_t *a = p->pcm[p->head];
		const int16_t *b = p->pcm[(p->head + 1) % PLAYBACK_CAPACITY];
		int fraction = (int)p->phase;

		for (int ch = 0; ch < 2; ++ch) {
			*out++ = (a[ch] * (UNITY - fraction) + b[ch] * fraction) / UNITY;
		}
		p->phase += step;
		unsigned consumed = p->phase / UNITY;

		p->phase %= UNITY;
		p->head = (p->head + consumed) % PLAYBACK_CAPACITY;
		p->level -= consumed;
	}
	return true;
}
