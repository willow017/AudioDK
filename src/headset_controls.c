#include "headset_controls.h"

static void cancel_click(struct headset *h)
{
	h->pressed[CALL_KEY] = false;
	h->deadline[CALL_KEY] = 0;
	h->second_click_until = 0;
	h->second_click = false;
}

void headset_recording(struct headset *h, bool active)
{
	h->recording = active;
	if (!active) {
		/* End local mute with the recording. Only the host owns LED_MUTE. */
		h->local_mute = false;
		h->pressed[MIC_KEY] = false;
	}
}

void headset_host_status(struct headset *h, uint16_t leds)
{
	enum call_state next = IDLE;
	bool ringing = (leds & (LED_RING | RINGER)) != 0;

	/* Never reject a waiting call by dropping an existing active call. */
	if (leds & LED_HOLD) {
		next = HELD;
	} else if (leds & LED_HOOK) {
		next = ACTIVE;
	} else if (ringing) {
		next = RINGING;
	}
	bool waiting = ringing && next != RINGING;

	if (waiting != h->call_waiting) {
		cancel_click(h);
		h->call_waiting = waiting;
	}
	h->unconfirmed_hook = false;
	h->host_mute = (leds & LED_MUTE) != 0;
	if (next != h->call) {
		cancel_click(h);
		h->call = next;
		h->pending = NONE;
	}
}

uint16_t headset_phone_bits(const struct headset *h)
{
	/* GET_REPORT and idle repeats must never replay relative actions. */
	if (h->pending == END_CALL) {
		return 0;
	}
	return (h->pending == ANSWER || h->call == ACTIVE || h->call == HELD ||
		h->unconfirmed_hook) ? HOOK : 0;
}

static void request(struct headset *h, enum call_request action, int64_t now)
{
	cancel_click(h);
	h->pending = action;
	h->confirm_at = now + CONFIG_DK_CALL_CONFIRM_TIMEOUT_MS;
	uint16_t bits = headset_phone_bits(h);

	if (action == REJECT) {
		bits = DECLINE;
	} else if (action == PAUSE_CALL || action == RESUME_CALL) {
		bits |= PHONE_FLASH;
	}
	if (!headset_send(PHONE, bits)) {
		h->pending = NONE;
	} else if (h->call == IDLE) {
		/* Some clients omit Ring and/or Off Hook. A second click after
		 * the multi-click window must still be able to put the hook down.
		 * Never infer a confirmed call or change LEDs from this fallback.
		 */
		h->unconfirmed_hook = action == ANSWER;
		h->pending = NONE;
	}
}

static void handle_call_key(struct headset *h, bool down, int64_t now)
{
	if (h->pending != NONE || h->call_waiting) {
		cancel_click(h);
		return;
	}
	if (down) {
		h->second_click = h->second_click_until != 0;
		h->second_click_until = 0;
		h->deadline[CALL_KEY] = now + CONFIG_DK_KEY_LONG_PRESS_MS;
	} else if (h->call == ACTIVE || h->call == HELD || h->unconfirmed_hook) {
		request(h, END_CALL, now);
	} else if (h->second_click) {
		request(h, REJECT, now);
	} else {
		h->second_click_until = now + CONFIG_DK_KEY_DOUBLE_CLICK_MS;
	}
}

void headset_key(struct headset *h, enum button key, bool down, int64_t now)
{
	if ((key == MIC_KEY && !h->recording) || h->pressed[key] == down) {
		return;
	}
	h->pressed[key] = down;
	if (!down) {
		h->deadline[key] = 0;
	}

	switch (key) {
	case UP_KEY:
	case DOWN_KEY:
		if (down) {
			headset_send(CONSUMER, key == UP_KEY ? VOL_UP : VOL_DOWN);
			h->deadline[key] = now + CONFIG_DK_KEY_REPEAT_DELAY_MS;
		}
		break;
	case CALL_KEY:
		handle_call_key(h, down, now);
		break;
	case MIC_KEY:
		if (down) {
			/* Local privacy mute survives unrelated or stale host reports. */
			h->local_mute = !headset_muted(h);
			h->host_mute = false;
			headset_send(PHONE, headset_phone_bits(h) | PHONE_MUTE);
		}
		break;
	case MEDIA_KEY:
		if (down) {
			h->media_down_at = now;
			h->deadline[key] = 0;
		} else if (now - h->media_down_at >= CONFIG_DK_KEY_LONG_PRESS_MS) {
			/* Wait for release to distinguish mute from the power gesture. */
			h->media_clicks = 0;
			if (now - h->media_down_at < HEADSET_POWER_HOLD_MS) {
				headset_send(CONSUMER, SPEAKER_MUTE);
			}
		} else {
			/* Delay single/double clicks until the next press window closes. */
			if (++h->media_clicks == 3) {
				h->media_clicks = 0;
				headset_send(CONSUMER, PREVIOUS_TRACK);
			} else {
				h->deadline[key] = now + CONFIG_DK_KEY_DOUBLE_CLICK_MS;
			}
		}
		break;
	default: break;
	}
}

void headset_tick(struct headset *h, int64_t now)
{
	if (h->pending != NONE && now >= h->confirm_at) {
		/* Revert to the last confirmed state, never synthesize a second hook event. */
		h->pending = NONE;
	}
	if (h->second_click_until && now >= h->second_click_until) {
		request(h, ANSWER, now);
	}
	for (int key = 0; key < BUTTON_COUNT; ++key) {
		if (!h->deadline[key] || now < h->deadline[key]) {
			continue;
		}
		if (key == DOWN_KEY || key == UP_KEY) {
			headset_send(CONSUMER, key == UP_KEY ? VOL_UP : VOL_DOWN);
			h->deadline[key] = now + CONFIG_DK_KEY_REPEAT_PERIOD_MS;
		} else if (key == MEDIA_KEY && !h->pressed[key]) {
			h->deadline[key] = 0;
			headset_send(CONSUMER, h->media_clicks == 1 ? PLAY_PAUSE : NEXT_TRACK);
			h->media_clicks = 0;
		} else {
			/* Consume the release after a long press. */
			h->deadline[key] = 0;
			h->pressed[key] = false;
			if (h->call == ACTIVE || h->call == HELD) {
				request(h, h->call == ACTIVE ? PAUSE_CALL : RESUME_CALL, now);
			}
		}
	}
}
