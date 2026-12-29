#pragma once

#include <stdbool.h>
#include <stdint.h>

enum report_id { CONSUMER = 1, PHONE, HOST_LEDS, VENDOR_CALL };
enum consumer_bits {
	VOL_UP = 1, VOL_DOWN = 2, SPEAKER_MUTE = 4, PLAY_PAUSE = 8,
	NEXT_TRACK = 16, PREVIOUS_TRACK = 32
};
enum phone_bits { HOOK = 1, PHONE_MUTE = 2, HOLD = 4 };
enum host_bits { LED_MUTE = 1, LED_HOOK = 2, LED_RING = 4, LED_HOLD = 8 };
enum button { DOWN_KEY, UP_KEY, MEDIA_KEY, MIC_KEY, CALL_KEY, BUTTON_COUNT };
enum call_state { IDLE, RINGING, ACTIVE, HELD };
enum call_request { NONE, ANSWER, REJECT, END_CALL, PAUSE_CALL, RESUME_CALL };

struct headset {
	enum call_state call;
	enum call_request pending;
	int64_t confirm_at;
	bool local_mute, host_mute, call_waiting;
	bool pressed[BUTTON_COUNT];
	int64_t deadline[BUTTON_COUNT];
	int64_t second_click_until;
	bool second_click;
	uint8_t media_clicks;
	uint8_t sequence;
};

static inline bool headset_muted(const struct headset *h)
{
	return h->local_mute || h->host_mute;
}

/* Invoked only by the control thread. Consumer events include a release. */
bool headset_send(enum report_id id, uint16_t value);
uint16_t headset_phone_bits(const struct headset *h);
void headset_host_status(struct headset *h, uint16_t leds);
void headset_key(struct headset *h, enum button key, bool down, int64_t now);
void headset_tick(struct headset *h, int64_t now);
