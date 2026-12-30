#include <errno.h>

#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>

#include "cs47l63_comm.h"
#include "cs47l63_reg_conf.h"
#include "dk_codec.h"

LOG_MODULE_REGISTER(dk_codec, LOG_LEVEL_INF);

static cs47l63_t chip;

/*
 * Write one CS47L63 register.
 */
static int write_one(uint32_t addr, uint32_t val)
{
    int rc;

    rc = cs47l63_write_reg(&chip, addr, val);

    if (rc) {
        LOG_ERR("Write 0x%x failed %d",
                (unsigned int)addr,
                rc);
    }

    return rc;
}

/*
 * Apply register configuration table.
 */
static int apply(const uint32_t table[][2], size_t n)
{
    for (size_t i = 0; i < n; i++) {

        if (table[i][0] == SPI_BUSY_WAIT) {
            k_busy_wait(table[i][1]);
        } else {
            int rc;

            rc = write_one(table[i][0], table[i][1]);

            if (rc) {
                return rc;
            }
        }
    }

    return 0;
}

#define LOAD(t)                                              \
    do {                                                     \
        int status = apply(t, ARRAY_SIZE(t));                \
        if (status) {                                        \
            return status;                                   \
        }                                                    \
    } while (0)

/*
 * Set headphone hardware volume and mute.
 *
 * CS47L63_OUT1L_VOLUME_1:
 *
 * Bit 9   : Volume update
 * Bit 8   : Mute
 * Bit 7:0 : Volume
 */
int dk_codec_output_set(uint8_t volume, bool mute)
{
    uint32_t value;

    if (volume > CONFIG_DK_USB_VOLUME_MAX) {
        return -EINVAL;
    }

    value = ((uint32_t)volume & CS47L63_OUT1L_VOL_MASK);

    if (mute) {
        value |= CS47L63_OUT1L_MUTE_MASK;
    }

    value |= CS47L63_OUT_VU;

    return write_one(CS47L63_OUT1L_VOLUME_1, value);
}

/* Reverse the Nordic PDM setup without touching ASP clocks or headphone
 * routing. Only the microphone uses MICB1B and LDO2 in this configuration.
 * Try all power-down writes even if an earlier SPI transaction fails.
 */
static int mic_power_down(void)
{
    static const uint32_t off[][2] = {
        { CS47L63_ASP1TX1_INPUT1, 0 },
        { CS47L63_ASP1TX2_INPUT1, 0 },
        { CS47L63_INPUT_CONTROL, 0 },
        { CS47L63_MICBIAS_CTRL5, 0x0272 & ~CS47L63_MICB1B_EN },
        { CS47L63_LDO2_CTRL1, 0x0005 & ~CS47L63_LDO2_EN },
    };
    int error = 0;

    for (size_t i = 0; i < ARRAY_SIZE(off); ++i) {
        int rc = write_one(off[i][0], off[i][1]);

        if (rc) {
            error = rc;
        }
    }
    return error;
}

static struct k_spinlock mic_lock;
static struct {
    bool stream;
    bool muted;
    bool suspended;
    bool powered;
    unsigned discard;
} mic;

static bool mic_requested(void)
{
    return mic.stream && !mic.muted && !mic.suspended;
}

static void mic_update(struct k_work *work);
static K_WORK_DELAYABLE_DEFINE(mic_work, mic_update);

static void mic_request(bool *field, bool value)
{
    k_spinlock_key_t key = k_spin_lock(&mic_lock);
    bool before = mic_requested();

    *field = value;
    bool changed = before != mic_requested();

    if (changed) {
        mic.powered = false;
    }
    k_spin_unlock(&mic_lock, key);
    if (changed) {
        k_work_reschedule(&mic_work, K_NO_WAIT);
    }
}

void dk_mic_stream(bool active)
{
    mic_request(&mic.stream, active);
}

void dk_mic_mute(bool muted)
{
    mic_request(&mic.muted, muted);
}

void dk_mic_suspend(bool suspended)
{
    mic_request(&mic.suspended, suspended);
}

static void mic_update(struct k_work *work)
{
    ARG_UNUSED(work);
    k_spinlock_key_t key = k_spin_lock(&mic_lock);
    bool enable = mic_requested();

    k_spin_unlock(&mic_lock, key);
    int rc = enable ? apply(pdm_mic_enable_configure,
                            ARRAY_SIZE(pdm_mic_enable_configure)) : mic_power_down();

    if (rc && enable) {
        mic_power_down();
    }

    key = k_spin_lock(&mic_lock);
    bool changed = enable != mic_requested();

    mic.powered = enable && !rc && !changed;
    /* Drain queued RX and in-flight DMA blocks before exposing samples. */
    mic.discard = CONFIG_I2S_NRFX_RX_BLOCK_COUNT + 2;
    k_spin_unlock(&mic_lock, key);

    if (changed) {
        k_work_reschedule(&mic_work, K_NO_WAIT);
    } else if (rc) {
        /* Do not delay a newer request already queued by the USB/HID thread. */
        k_work_schedule(&mic_work, K_MSEC(100));
    } else {
        LOG_INF("PDM mic %s", enable ? "on" : "off");
    }
}

bool dk_mic_accept_block(void)
{
    k_spinlock_key_t key = k_spin_lock(&mic_lock);
    bool accept = mic.powered && !mic.discard;

    if (mic.powered && mic.discard) {
        --mic.discard;
    }
    k_spin_unlock(&mic_lock, key);
    return accept;
}

bool dk_mic_ready(void)
{
    k_spinlock_key_t key = k_spin_lock(&mic_lock);
    bool ready = mic.powered && !mic.discard;

    k_spin_unlock(&mic_lock, key);
    return ready;
}

/*
 * Initialize audio codec.
 */
int dk_codec_init(void)
{
    int rc;

    rc = cs47l63_comm_init(&chip);

    if (rc) {
        return rc;
    }

    LOG_INF("CS47L63 ID=0x%x",
            (unsigned int)chip.devid);

    LOAD(soft_reset);

    chip.state = CS47L63_STATE_STANDBY;

    LOAD(clock_configuration);

    LOAD(GPIO_configuration);

    LOAD(asp1_enable);

    LOAD(output_enable);

    /*
     * Set initial headphone volume.
     */
    rc = dk_codec_output_set(CONFIG_DK_VOLUME, false);

    if (rc) {
        return rc;
    }

    rc = mic_power_down();
    if (rc) {
        return rc;
    }

    LOAD(FLL_toggle);

    LOG_INF("ASP1 + HP configured, PDM off, volume=%d",
            CONFIG_DK_VOLUME);

    return 0;
}

/*
 * Restart FLL after streaming starts.
 */
static void restart(struct k_work *work)
{
    ARG_UNUSED(work);

    int rc = apply(FLL_toggle, ARRAY_SIZE(FLL_toggle));

    if (rc) {
        LOG_ERR("FLL restart failed %d", rc);
    }
}

static K_WORK_DELAYABLE_DEFINE(relock, restart);

void dk_stream_started(void)
{
    /*
     * USB callback must not sleep or transact on SPI.
     */
    k_work_reschedule(&relock, K_MSEC(8));
}
