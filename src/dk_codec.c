#include <errno.h>

#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>

#include "cs47l63_comm.h"
#include "cs47l63_reg_conf.h"
#include "dk_codec.h"

LOG_MODULE_REGISTER(dk_codec, LOG_LEVEL_INF);

static cs47l63_t chip;
static uint32_t codec_led_config;
static atomic_t requested_paths, codec_stopped;
#define HP_PATH BIT(0)
#define MIC_PATH BIT(1)

/*
 * Write one CS47L63 register.
 */
static int write_codec_register(uint32_t register_address, uint32_t register_value)
{
    int rc;

    rc = cs47l63_write_reg(&chip, register_address, register_value);

    if (rc) {
        LOG_ERR("Write 0x%x failed %d",
                (unsigned int)register_address,
                rc);
    }

    return rc;
}

/*
 * Apply register configuration table.
 */
static int apply_register_table(const uint32_t table[][2], size_t entry_count)
{
    for (size_t entry_index = 0; entry_index < entry_count; entry_index++) {

        if (table[entry_index][0] == SPI_BUSY_WAIT) {
            k_busy_wait(table[entry_index][1]);
        } else {
            int rc;

            uint32_t address = table[entry_index][0];
            uint32_t value = table[entry_index][1];

            /* The SDK turns the CODEC LED on at boot. Keep its GPIO setup
             * but start with the level low to avoid a flash before capture.
             */
            if (table == GPIO_configuration && address == CS47L63_GPIO10_CTRL1) {
                codec_led_config = value & ~CS47L63_GP10_LVL;
                value = codec_led_config;
            }
            rc = write_codec_register(address, value);

            if (rc) {
                return rc;
            }
        }
    }

    return 0;
}

#define LOAD_REGISTER_TABLE(register_table)                                                     \
    do {                                                                                        \
        int status = apply_register_table(register_table, ARRAY_SIZE(register_table));          \
        if (status) {                                                                           \
            return status;                                                                      \
        }                                                                                       \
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

    if (atomic_get(&codec_stopped)) {
        return -ESHUTDOWN;
    }
    if (volume > CONFIG_DK_USB_VOLUME_MAX) {
        return -EINVAL;
    }

    value = ((uint32_t)volume & CS47L63_OUT1L_VOL_MASK);

    if (mute) {
        value |= CS47L63_OUT1L_MUTE_MASK;
    }

    value |= CS47L63_OUT_VU;

    return write_codec_register(CS47L63_OUT1L_VOLUME_1, value);
}

/* Reverse the Nordic PDM setup without touching ASP clocks or headphone
 * routing. Only the microphone uses MICB1B and LDO2 in this configuration.
 * Try all power-down writes even if an earlier SPI transaction fails.
 */
static int mic_power_down(void)
{
    static const uint32_t mic_shutdown_table[][2] = {
        { CS47L63_ASP1TX1_INPUT1, 0 },
        { CS47L63_ASP1TX2_INPUT1, 0 },
        { CS47L63_INPUT_CONTROL, 0 },
        { CS47L63_MICBIAS_CTRL5, 0x0272 & ~CS47L63_MICB1B_EN },
        { CS47L63_LDO2_CTRL1, 0x0005 & ~CS47L63_LDO2_EN },
    };
    int error = 0;

    for (size_t entry_index = 0; entry_index < ARRAY_SIZE(mic_shutdown_table); ++entry_index) {
        int rc = write_codec_register(mic_shutdown_table[entry_index][0],
                                      mic_shutdown_table[entry_index][1]);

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
    int rc = enable ? apply_register_table(pdm_mic_enable_configure,
                                           ARRAY_SIZE(pdm_mic_enable_configure)) : mic_power_down();

    if (rc && enable) {
        mic_power_down();
    }

    key = k_spin_lock(&mic_lock);
    bool changed = enable != mic_requested();

    bool mic_enabled = enable && !rc && !changed;
    mic.powered = mic_enabled;
    /* Drain queued RX and in-flight DMA blocks before exposing samples. */
    mic.discard = CONFIG_I2S_NRFX_RX_BLOCK_COUNT + 2;
    k_spin_unlock(&mic_lock, key);

    /* GPIO10 follows completed PDM transitions. LED errors are logged by
     * write_codec_register and must not change the audio retry policy.
     */
    if (!changed && !rc) {
        uint32_t led_value = codec_led_config | (mic_enabled ? CS47L63_GP10_LVL : 0);
        write_codec_register(CS47L63_GPIO10_CTRL1, led_value);
    }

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

    LOAD_REGISTER_TABLE(soft_reset);

    chip.state = CS47L63_STATE_STANDBY;

    LOAD_REGISTER_TABLE(clock_configuration);

    LOAD_REGISTER_TABLE(GPIO_configuration);

    LOAD_REGISTER_TABLE(asp1_enable);

    LOAD_REGISTER_TABLE(output_disable);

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

    rc = write_codec_register(CS47L63_FLL1_CONTROL1, 0);
    if (rc) {
        return rc;
    }

    LOG_INF("Codec standby, volume=%d",
            CONFIG_DK_VOLUME);

    return 0;
}

/*
 * Restart FLL after streaming starts.
 */
static void restart_fll(struct k_work *work)
{
    ARG_UNUSED(work);

    if (!atomic_get(&requested_paths) || atomic_get(&codec_stopped)) {
        return;
    }
    int rc = apply_register_table(FLL_toggle, ARRAY_SIZE(FLL_toggle));

    if (rc) {
        LOG_ERR("FLL restart failed %d", rc);
    }
}

static K_WORK_DELAYABLE_DEFINE(fll_relock_work, restart_fll);

void dk_stream_started(void)
{
    /*
     * USB callback must not sleep or transact on SPI.
     */
    k_work_reschedule(&fll_relock_work, K_MSEC(8));
}

/* Serialized with volume, PDM and relock on the system workqueue. */
static void update_codec_paths(struct k_work *work);
static K_WORK_DELAYABLE_DEFINE(path_work, update_codec_paths);

static void update_codec_paths(struct k_work *work)
{
    static unsigned applied_paths;
    static bool retry_pending;
    unsigned desired_paths = atomic_get(&requested_paths);
    int rc = 0;

    if (atomic_get(&codec_stopped)) {
        return;
    }
    if (desired_paths && (!applied_paths || retry_pending)) {
        rc = write_codec_register(CS47L63_FLL1_CONTROL1, 1);
    }
    if (!rc && (retry_pending || ((applied_paths ^ desired_paths) & HP_PATH))) {
        rc = (desired_paths & HP_PATH) ? apply_register_table(output_enable, ARRAY_SIZE(output_enable))
                                : apply_register_table(output_disable, ARRAY_SIZE(output_disable));
    }
    if (!desired_paths) {
        rc |= write_codec_register(CS47L63_FLL1_CONTROL1, 0);
    }
    retry_pending = rc != 0;
    if (rc) {
        k_work_schedule(&path_work, K_MSEC(100));
    } else {
        applied_paths = desired_paths;
    }
}

void dk_codec_paths(bool playback, bool capture)
{
    unsigned desired_paths = (playback ? HP_PATH : 0) | (capture ? MIC_PATH : 0);

    if (atomic_set(&requested_paths, desired_paths) != desired_paths) {
        k_work_reschedule(&path_work, K_NO_WAIT);
    }
}

void dk_codec_shutdown(void)
{
    struct k_work_sync sync;

    atomic_set(&codec_stopped, 1);
    k_work_cancel_delayable_sync(&fll_relock_work, &sync);
    k_work_cancel_delayable_sync(&path_work, &sync);
    k_work_cancel_delayable_sync(&mic_work, &sync);
    apply_register_table(output_disable, ARRAY_SIZE(output_disable));
    mic_power_down();
    write_codec_register(CS47L63_ASP1_ENABLES1, 0);
    write_codec_register(CS47L63_FLL1_CONTROL1, 0);
    write_codec_register(CS47L63_GPIO10_CTRL1, 0);
}
