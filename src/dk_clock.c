/* Audio DK only. Match NCS 3.4.3 nrf_audio/src/modules/audio_i2s.c.
 * Apply the prescalers at init, before DMA starts. Never edit live registers. */
#include <nrfx_i2s.h>
#include <zephyr/sys/atomic.h>
#include "dk_clock.h"
static atomic_t calls;
int dk_clock_calls(void) { return (int)atomic_get(&calls); }

extern __typeof__(nrfx_i2s_init) __real_nrfx_i2s_init;
int __wrap_nrfx_i2s_init(nrfx_i2s_t *inst, const nrfx_i2s_config_t *cfg,
                         nrfx_i2s_data_handler_t cb);
int __wrap_nrfx_i2s_init(nrfx_i2s_t *inst, const nrfx_i2s_config_t *cfg,
                         nrfx_i2s_data_handler_t cb)
{
    if (!cfg) return __real_nrfx_i2s_init(inst, cfg, cb);
    nrfx_i2s_config_t local = *cfg;
    local.clksrc = NRF_I2S_CLKSRC_ACLK;
    local.prescalers.enable_bypass = false;
    local.prescalers.ratio = NRF_I2S_RATIO_128X;
    local.prescalers.mck_setup = 0x66666000;
    int rc = __real_nrfx_i2s_init(inst, &local, cb);
    if (!rc) atomic_inc(&calls);
    return rc;
}
