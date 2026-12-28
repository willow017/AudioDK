#pragma once

#include <stdint.h>
#include <stdbool.h>

/*
 * USB Audio Class 2 volume unit:
 *
 * 1 dB   = 256
 * 0.5 dB = 128
 */
#define USB_VOLUME_DB_UNIT          256

#define USB_VOLUME_STEP             128

#define USB_VOLUME_MIN              (-64 * USB_VOLUME_DB_UNIT)

#define USB_VOLUME_MAX              \
    (USB_VOLUME_MIN +               \
     CONFIG_DK_USB_VOLUME_MAX * USB_VOLUME_STEP)

#define USB_VOLUME_DEFAULT          \
    (USB_VOLUME_MIN +               \
     CONFIG_DK_VOLUME * USB_VOLUME_STEP)

/*
 * Get requested master volume in UAC2 units.
 */
int16_t usb_volume_get(void);

/*
 * Set master volume in UAC2 units.
 */
int usb_volume_set(int16_t volume);

/*
 * Get requested master mute state.
 */
bool usb_mute_get(void);

/*
 * Set master mute state.
 */
int usb_mute_set(bool mute);