#pragma once

#include <stdbool.h>
#include <stdint.h>

#define HEADSET_POWER_HOLD_MS 3000

enum report_id { CONSUMER = 1, PHONE = 2 };
enum consumer_bits {
	VOL_UP = 1, VOL_DOWN = 2, SPEAKER_MUTE = 4, PLAY_PAUSE = 8,
	NEXT_TRACK = 16, PREVIOUS_TRACK = 32
};
enum phone_bits { HOOK = 1, PHONE_MUTE = 1 << 3, PHONE_FLASH = 1 << 4, DECLINE = 1 << 11 };
enum host_bits {
	LED_HOOK = 1, LED_MUTE = 2, LED_RING = 4, LED_HOLD = 8,
	LED_MIC = 16, LED_ONLINE = 32, RINGER = 64
};

/* Return the follow-up state after a momentary button event. */
static inline uint16_t headset_release(enum report_id id, uint16_t value)
{
	return id == PHONE ? value & HOOK : 0;
}
enum button { DOWN_KEY, UP_KEY, MEDIA_KEY, MIC_KEY, CALL_KEY, BUTTON_COUNT };
enum call_state { IDLE, RINGING, ACTIVE, HELD };
enum call_request { NONE, ANSWER, REJECT, END_CALL, PAUSE_CALL, RESUME_CALL };

struct headset {
	enum call_state call;
	enum call_request pending;
	int64_t confirm_at;
	bool recording, local_mute, host_mute, call_waiting;
	bool pressed[BUTTON_COUNT];
	int64_t deadline[BUTTON_COUNT];
	int64_t media_down_at;
	int64_t second_click_until;
	bool second_click;
	uint8_t media_clicks;
	bool unconfirmed_hook;
};

static inline bool headset_muted(const struct headset *headset)
{
	return headset->local_mute || headset->host_mute;
}

/* Invoked only by the control thread. Consumer events include a release. */
bool headset_send(enum report_id id, uint16_t value);
uint16_t headset_phone_bits(const struct headset *headset);
void headset_recording(struct headset *headset, bool active);
void headset_host_status(struct headset *headset, uint16_t leds);
void headset_key(struct headset *headset, enum button key, bool pressed, int64_t now_ms);
void headset_tick(struct headset *headset, int64_t now_ms);
