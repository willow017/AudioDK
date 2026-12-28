#include <errno.h>
#include <stdint.h>
#include <stdbool.h>

#include <zephyr/kernel.h>
#include <zephyr/sys/atomic.h>
#include <zephyr/sys/util.h>
#include <zephyr/logging/log.h>

#include "usb_volume.h"
#include "dk_codec.h"

LOG_MODULE_REGISTER(usb_volume, LOG_LEVEL_INF);

/*
 * Combined output state:
 *
 * Bits 7:0 : Codec volume
 * Bit  8   : Mute
 */
#define OUTPUT_VOLUME_MASK       0xFF
#define OUTPUT_MUTE_BIT          BIT(8)

#define OUTPUT_RETRY_MAX         3
#define OUTPUT_RETRY_DELAY_MS    10

BUILD_ASSERT(CONFIG_DK_VOLUME <= CONFIG_DK_USB_VOLUME_MAX,
             "Invalid default headphone volume");

BUILD_ASSERT(CONFIG_DK_USB_VOLUME_MAX <= 128,
             "Invalid maximum headphone volume");

BUILD_ASSERT(USB_VOLUME_MAX <= 0,
             "Positive headphone gain is disabled");

/*
 * Requested output state.
 *
 * Initial state matches dk_codec_init().
 */
static atomic_t requested_state =
    ATOMIC_INIT(CONFIG_DK_VOLUME);

/*
 * Last state successfully written to hardware.
 *
 * Accessed only by the system workqueue.
 */
static atomic_val_t applied_state = CONFIG_DK_VOLUME;

static atomic_val_t retry_state = CONFIG_DK_VOLUME;

static unsigned int retry_count;

static void output_work_handler(struct k_work *work);

static K_WORK_DELAYABLE_DEFINE(output_work,
                                output_work_handler);

/*
 * Translate Codec register value into UAC2 volume units.
 */
static int16_t codec_to_usb_volume(uint8_t value)
{
    return (int16_t)(USB_VOLUME_MIN +
                     (int32_t)value * USB_VOLUME_STEP);
}

/*
 * Translate UAC2 volume into Codec register value.
 */
static uint8_t usb_to_codec_volume(int16_t value)
{
    int32_t offset;

    offset = (int32_t)value - USB_VOLUME_MIN;

    return (uint8_t)(offset / USB_VOLUME_STEP);
}

/*
 * Schedule an output update.
 *
 * k_work_schedule keeps the earliest pending deadline.
 * Continuous volume changes therefore do not indefinitely
 * postpone a hardware update.
 */
static int schedule_output_update(void)
{
    int ret;

    ret = k_work_schedule(
        &output_work,
        K_MSEC(CONFIG_DK_USB_VOLUME_DELAY_MS)
    );

    return ret < 0 ? ret : 0;
}

/*
 * Atomically change selected state bits.
 */
static int update_output_state(atomic_val_t mask,
                               atomic_val_t value)
{
    atomic_val_t old_state;
    atomic_val_t new_state;
    int ret;

    do {
        old_state = atomic_get(&requested_state);

        new_state = (old_state & ~mask) |
                    (value & mask);

        if (new_state == old_state) {
            return 0;
        }

    } while (!atomic_cas(&requested_state,
                         old_state,
                         new_state));

    ret = schedule_output_update();

    if (ret < 0) {
        /*
         * Restore the previous state if no newer
         * request has arrived.
         */
        (void)atomic_cas(&requested_state,
                         new_state,
                         old_state);
    }

    return ret;
}

/*
 * Apply requested volume and mute to CS47L63.
 */
static void output_work_handler(struct k_work *work)
{
    atomic_val_t state;

    uint8_t volume;
    bool mute;

    int ret;

    ARG_UNUSED(work);

    state = atomic_get(&requested_state);

    if (state == applied_state) {
        retry_count = 0;
        return;
    }

    if (state != retry_state) {
        retry_state = state;
        retry_count = 0;
    }

    volume = (uint8_t)(state & OUTPUT_VOLUME_MASK);

    mute = (state & OUTPUT_MUTE_BIT) != 0;

    ret = dk_codec_output_set(volume, mute);

    if (ret == 0) {

        applied_state = state;

        retry_count = 0;

        LOG_DBG("Volume=%u mute=%u",
                (unsigned int)volume,
                (unsigned int)mute);

    } else {

        retry_count++;

        LOG_ERR("Volume update failed: %d, retry=%u",
                ret,
                retry_count);

        if (retry_count <= OUTPUT_RETRY_MAX) {

            ret = k_work_schedule(
                &output_work,
                K_MSEC(OUTPUT_RETRY_DELAY_MS)
            );

            if (ret >= 0) {
                return;
            }
        }

        /*
         * Keep newer host requests intact.
         */
        (void)atomic_cas(&requested_state,
                         state,
                         applied_state);

        retry_count = 0;
    }

    /*
     * A newer request may have arrived during SPI access.
     */
    if (atomic_get(&requested_state) != applied_state) {

        ret = schedule_output_update();

        if (ret < 0) {
            LOG_ERR("Cannot schedule volume update: %d",
                    ret);
        }
    }
}

/*
 * Get current requested USB master volume.
 */
int16_t usb_volume_get(void)
{
    atomic_val_t state;

    state = atomic_get(&requested_state);

    return codec_to_usb_volume(
        (uint8_t)(state & OUTPUT_VOLUME_MASK)
    );
}

/*
 * Set USB master volume.
 */
int usb_volume_set(int16_t volume)
{
    int32_t normalized;
    uint8_t codec_volume;

    /*
     * Limit volume to the advertised range.
     */
    normalized = CLAMP((int32_t)volume,
                       USB_VOLUME_MIN,
                       USB_VOLUME_MAX);

    /*
     * Round to the nearest 0.5 dB.
     */
    normalized -= USB_VOLUME_MIN;

    normalized =
        ((normalized + USB_VOLUME_STEP / 2) /
         USB_VOLUME_STEP) * USB_VOLUME_STEP;

    normalized += USB_VOLUME_MIN;

    codec_volume =
        usb_to_codec_volume((int16_t)normalized);

    return update_output_state(
        OUTPUT_VOLUME_MASK,
        codec_volume
    );
}

/*
 * Get requested mute state.
 */
bool usb_mute_get(void)
{
    atomic_val_t state;

    state = atomic_get(&requested_state);

    return (state & OUTPUT_MUTE_BIT) != 0;
}

/*
 * Set requested mute state.
 */
int usb_mute_set(bool mute)
{
    return update_output_state(
        OUTPUT_MUTE_BIT,
        mute ? OUTPUT_MUTE_BIT : 0
    );
}