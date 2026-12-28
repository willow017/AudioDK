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

    LOAD(pdm_mic_enable_configure);

    LOAD(FLL_toggle);

    LOG_INF("ASP1 + HP + PDM configured, volume=%d",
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