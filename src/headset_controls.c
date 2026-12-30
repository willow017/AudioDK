#include "headset_controls.h"

static void cancel_call_click(struct headset *headset)
{
	headset->pressed[CALL_KEY] = false;
	headset->deadline[CALL_KEY] = 0;
	headset->second_click_until = 0;
	headset->second_click = false;
}

void headset_recording(struct headset *headset, bool active)
{
	headset->recording = active;
	if (!active) {
		/* End local mute with the recording. Only the host owns LED_MUTE. */
		headset->local_mute = false;
		headset->pressed[MIC_KEY] = false;
	}
}

void headset_host_status(struct headset *headset, uint16_t leds)
{
	enum call_state next_call_state = IDLE;
	bool ringing = (leds & (LED_RING | RINGER)) != 0;

	/* Never reject a waiting call by dropping an existing active call. */
	if (leds & LED_HOLD) {
		next_call_state = HELD;
	} else if (leds & LED_HOOK) {
		next_call_state = ACTIVE;
	} else if (ringing) {
		next_call_state = RINGING;
	}
	bool call_waiting = ringing && next_call_state != RINGING;

	if (call_waiting != headset->call_waiting) {
		cancel_call_click(headset);
		headset->call_waiting = call_waiting;
	}
	headset->unconfirmed_hook = false;
	headset->host_mute = (leds & LED_MUTE) != 0;
	if (next_call_state != headset->call) {
		cancel_call_click(headset);
		headset->call = next_call_state;
		headset->pending = NONE;
	}
}

uint16_t headset_phone_bits(const struct headset *headset)
{
	/* GET_REPORT and idle repeats must never replay relative actions. */
	if (headset->pending == END_CALL) {
		return 0;
	}
	return (headset->pending == ANSWER || headset->call == ACTIVE || headset->call == HELD ||
		headset->unconfirmed_hook) ? HOOK : 0;
}

static void request_call_action(struct headset *headset, enum call_request action, int64_t now_ms)
{
	cancel_call_click(headset);
	headset->pending = action;
	headset->confirm_at = now_ms + CONFIG_DK_CALL_CONFIRM_TIMEOUT_MS;
	uint16_t report_bits = headset_phone_bits(headset);

	if (action == REJECT) {
		report_bits = DECLINE;
	} else if (action == PAUSE_CALL || action == RESUME_CALL) {
		report_bits |= PHONE_FLASH;
	}
	if (!headset_send(PHONE, report_bits)) {
		headset->pending = NONE;
	} else if (headset->call == IDLE) {
		/* Some clients omit Ring and/or Off Hook. A second click after
		 * the multi-click window must still be able to put the hook down.
		 * Never infer a confirmed call or change LEDs from this fallback.
		 */
		headset->unconfirmed_hook = action == ANSWER;
		headset->pending = NONE;
	}
}

static void handle_call_key(struct headset *headset, bool pressed, int64_t now_ms)
{
	if (headset->pending != NONE || headset->call_waiting) {
		cancel_call_click(headset);
		return;
	}
	if (pressed) {
		headset->second_click = headset->second_click_until != 0;
		headset->second_click_until = 0;
		headset->deadline[CALL_KEY] = now_ms + CONFIG_DK_KEY_LONG_PRESS_MS;
	} else if (headset->call == ACTIVE || headset->call == HELD || headset->unconfirmed_hook) {
		request_call_action(headset, END_CALL, now_ms);
	} else if (headset->second_click) {
		request_call_action(headset, REJECT, now_ms);
	} else {
		headset->second_click_until = now_ms + CONFIG_DK_KEY_DOUBLE_CLICK_MS;
	}
}

void headset_key(struct headset *headset, enum button key, bool pressed, int64_t now_ms)
{
	if ((key == MIC_KEY && !headset->recording) || headset->pressed[key] == pressed) {
		return;
	}
	headset->pressed[key] = pressed;
	if (!pressed) {
		headset->deadline[key] = 0;
	}

	switch (key) {
	case UP_KEY:
	case DOWN_KEY:
		if (pressed) {
			headset_send(CONSUMER, key == UP_KEY ? VOL_UP : VOL_DOWN);
			headset->deadline[key] = now_ms + CONFIG_DK_KEY_REPEAT_DELAY_MS;
		}
		break;
	case CALL_KEY:
		handle_call_key(headset, pressed, now_ms);
		break;
	case MIC_KEY:
		if (pressed) {
			/* Local privacy mute survives unrelated or stale host reports. */
			headset->local_mute = !headset_muted(headset);
			headset->host_mute = false;
			headset_send(PHONE, headset_phone_bits(headset) | PHONE_MUTE);
		}
		break;
	case MEDIA_KEY:
		if (pressed) {
			headset->media_down_at = now_ms;
			headset->deadline[key] = 0;
		} else if (now_ms - headset->media_down_at >= CONFIG_DK_KEY_LONG_PRESS_MS) {
			/* Wait for release to distinguish mute from the power gesture. */
			headset->media_clicks = 0;
			if (now_ms - headset->media_down_at < HEADSET_POWER_HOLD_MS) {
				headset_send(CONSUMER, SPEAKER_MUTE);
			}
		} else {
			/* Delay single/double clicks until the next press window closes. */
			if (++headset->media_clicks == 3) {
				headset->media_clicks = 0;
				headset_send(CONSUMER, PREVIOUS_TRACK);
			} else {
				headset->deadline[key] = now_ms + CONFIG_DK_KEY_DOUBLE_CLICK_MS;
			}
		}
		break;
	default: break;
	}
}

void headset_tick(struct headset *headset, int64_t now_ms)
{
	if (headset->pending != NONE && now_ms >= headset->confirm_at) {
		/* Revert to the last confirmed state, never synthesize a second hook event. */
		headset->pending = NONE;
	}
	if (headset->second_click_until && now_ms >= headset->second_click_until) {
		request_call_action(headset, ANSWER, now_ms);
	}
	for (int key = 0; key < BUTTON_COUNT; ++key) {
		if (!headset->deadline[key] || now_ms < headset->deadline[key]) {
			continue;
		}
		if (key == DOWN_KEY || key == UP_KEY) {
			headset_send(CONSUMER, key == UP_KEY ? VOL_UP : VOL_DOWN);
			headset->deadline[key] = now_ms + CONFIG_DK_KEY_REPEAT_PERIOD_MS;
		} else if (key == MEDIA_KEY && !headset->pressed[key]) {
			headset->deadline[key] = 0;
			headset_send(CONSUMER, headset->media_clicks == 1 ? PLAY_PAUSE : NEXT_TRACK);
			headset->media_clicks = 0;
		} else {
			/* Consume the release after a long press. */
			headset->deadline[key] = 0;
			headset->pressed[key] = false;
			if (headset->call == ACTIVE || headset->call == HELD) {
				request_call_action(headset, headset->call == ACTIVE ? PAUSE_CALL : RESUME_CALL, now_ms);
			}
		}
	}
}
