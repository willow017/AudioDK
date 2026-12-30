#pragma once

#include <stdbool.h>
#include <zephyr/usb/usbd.h>

/* Sampled on the next shutdown. No flash writes. */
void headset_power_set_keep_usb(bool keep);
bool headset_power_keep_usb(void);
bool headset_power_off(void);
bool headset_power_suspended(void);
void headset_power_key(bool down);
void headset_power_streams(bool playback, bool capture);
void headset_power_suspend(bool suspended);
int headset_power_boot(void);
void headset_power_run(struct usbd_context *usb, void (*log_stats)(void));

/* Audio owner synchronizes these transitions with UAC2 callbacks. */
void headset_audio_pause(bool paused);
