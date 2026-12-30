/* Audio DK only. Match NCS 3.4.3 nrf_audio/src/modules/audio_i2s.c.
 * Apply the prescalers at init, before DMA starts. Never edit live registers. */
#include <nrfx_i2s.h>
#include <zephyr/sys/atomic.h>
#include "dk_clock.h"
static atomic_t i2s_init_count;
int dk_clock_calls(void) { return (int)atomic_get(&i2s_init_count); }

extern __typeof__(nrfx_i2s_init) __real_nrfx_i2s_init;
int __wrap_nrfx_i2s_init(nrfx_i2s_t *instance, const nrfx_i2s_config_t *config,
                         nrfx_i2s_data_handler_t data_handler);
int __wrap_nrfx_i2s_init(nrfx_i2s_t *instance, const nrfx_i2s_config_t *config,
                         nrfx_i2s_data_handler_t data_handler)
{
    if (!config)
        return __real_nrfx_i2s_init(instance, config, data_handler);
    nrfx_i2s_config_t clock_config = *config;
    clock_config.clksrc = NRF_I2S_CLKSRC_ACLK;
    clock_config.prescalers.enable_bypass = false;
    clock_config.prescalers.ratio = NRF_I2S_RATIO_128X;
    clock_config.prescalers.mck_setup = 0x66666000;
    int rc = __real_nrfx_i2s_init(instance, &clock_config, data_handler);
    if (!rc)
        atomic_inc(&i2s_init_count);
    return rc;
}
