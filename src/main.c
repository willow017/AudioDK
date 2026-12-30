/*
 * Copyright (c) 2023-2024 Nordic Semiconductor ASA
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <stdint.h>
#include <stdlib.h>

#include <sample_usbd.h>
#include "feedback.h"
#include "adaptive_playback.h"
#include "dk_codec.h"
#include "dk_clock.h"
#include "headset_hid.h"
#include "power_manager.h"
static atomic_t usb_busy, read_wait;
#include "pcm.h"
#include <zephyr/sys/atomic.h>
#include <hal/nrf_i2s.h>
static atomic_t fifo_empty, fifo_full, fifo_level;
static atomic_t out_bytes, in_bytes, hp_peak, mic_l, mic_r, failures;
static void record_peak(atomic_t *peak, int value)
{
    atomic_val_t previous_peak = atomic_get(peak);
    while (value > previous_peak && !atomic_cas(peak, previous_peak, value)) {
        previous_peak = atomic_get(peak);
    }
}
static void process_capture_block(void *block, size_t bytes)
{
    if (!dk_mic_accept_block()) {
        memset(block, 0, bytes);
        return;
    }
    int peaks[2] = {0};
    audio_capture_process(block, bytes/4, IS_ENABLED(CONFIG_DK_MIC_RIGHT), peaks);
    record_peak(&mic_l, peaks[0]);
    record_peak(&mic_r, peaks[1]);
}

#include <zephyr/device.h>
#include <zephyr/usb/usbd.h>
#include <zephyr/usb/class/usbd_uac2.h>
#include <zephyr/drivers/i2s.h>
#include <zephyr/logging/log.h>

LOG_MODULE_REGISTER(uac2_sample, LOG_LEVEL_INF);

#define HEADPHONES_OUT_TERMINAL_ID UAC2_ENTITY_ID(DT_NODELABEL(out_terminal))
#define MICROPHONE_IN_TERMINAL_ID UAC2_ENTITY_ID(DT_NODELABEL(in_terminal))

#define FS_SAMPLES_PER_SOF  48
#define HS_SAMPLES_PER_SOF  6
#define MAX_SAMPLES_PER_SOF MAX(FS_SAMPLES_PER_SOF, HS_SAMPLES_PER_SOF)
#define SAMPLE_FREQUENCY    (FS_SAMPLES_PER_SOF * 1000)
#define SAMPLE_BIT_WIDTH    16
#define NUMBER_OF_CHANNELS  2
#define BYTES_PER_SAMPLE    DIV_ROUND_UP(SAMPLE_BIT_WIDTH, 8)
#define BYTES_PER_SLOT      (BYTES_PER_SAMPLE * NUMBER_OF_CHANNELS)
#define MIN_BLOCK_SIZE      ((MAX_SAMPLES_PER_SOF - 1) * BYTES_PER_SLOT)
#define BLOCK_SIZE          (MAX_SAMPLES_PER_SOF * BYTES_PER_SLOT)
#define MAX_BLOCK_SIZE      ((MAX_SAMPLES_PER_SOF + 1) * BYTES_PER_SLOT)

/* DMA and host transfers have independent lifetimes. */
#define DK_POOL(name, block_count) \
	K_MEM_SLAB_DEFINE_STATIC(name, ROUND_UP(MAX_BLOCK_SIZE, UDC_BUF_GRANULARITY), \
				 block_count, UDC_BUF_ALIGN)
DK_POOL(i2s_tx_slab, 14);
DK_POOL(i2s_rx_slab, 18);
DK_POOL(usb_in_slab, 8);

struct usb_i2s_ctx {
	const struct device *i2s_dev;
	bool paused;
	bool headphones_enabled;
	bool microphone_enabled;
	bool i2s_started;
	bool rx_started;
	bool microframes;
	/* Counter used to determine when to start I2S and then when to start
	 * sending RX packets to host. Overflows are not a problem because this
	 * variable is not necessary after both I2S and RX is started.
	 */
	uint8_t i2s_counter;
	struct feedback_ctx *fb;
	struct adaptive_playback playback;

	/* Leftover samples from I2S receive buffer, already compacted to mono,
	 * that were not sent to host. The buffer, if not NULL, is allocated
	 * from I2S RX slab.
	 */
	uint8_t *pending_mic_buf;
	uint8_t pending_mic_samples;

	/* Rolling bit buffers for tracking nominal + 1 and nominal - 1 samples
	 * sent. Bits are mutually exclusive, i.e.:
	 *   plus_ones | minus_ones = plus_ones ^ minus_ones
	 *
	 * Used to avoid overcompensation in feedback regulator. LSBs indicate
	 * latest write size.
	 */
	uint32_t plus_ones;
	uint32_t minus_ones;
};

static void clear_pending_mic(struct usb_i2s_ctx *ctx)
{
	if (ctx->pending_mic_buf) {
		k_mem_slab_free(&i2s_rx_slab, ctx->pending_mic_buf);
		ctx->pending_mic_buf = NULL;
		ctx->pending_mic_samples = 0;
	}
}

static void reset_audio(struct usb_i2s_ctx *ctx, bool write_failed)
{
	/* On underrun nrfx may already have stopped and uninitialized I2S.
	 * PREPARE purges an errored stream. DROP handles a live/full queue.
	 */
	if (!write_failed ||
	    i2s_trigger(ctx->i2s_dev, I2S_DIR_BOTH, I2S_TRIGGER_PREPARE) != 0) {
		i2s_trigger(ctx->i2s_dev, I2S_DIR_BOTH, I2S_TRIGGER_DROP);
	}
	ctx->i2s_started = false;
	ctx->rx_started = false;
	ctx->i2s_counter = 0;
	ctx->plus_ones = ctx->minus_ones = 0;
	playback_reset(&ctx->playback);
	clear_pending_mic(ctx);
}

static K_MUTEX_DEFINE(audio_lock);

static void update_audio_paths(struct usb_i2s_ctx *ctx)
{
	bool playback = !ctx->paused && ctx->headphones_enabled;
	bool capture = !ctx->paused && ctx->microphone_enabled;

	feedback_enable(playback || capture);
	dk_codec_paths(playback, capture);
}

static void uac2_terminal_update_cb(const struct device *dev, uint8_t terminal,
				    bool enabled, bool microframes,
				    void *user_data)
{
	struct usb_i2s_ctx *ctx = user_data;

	LOG_INF("terminal=%u enabled=%u", terminal, enabled);
	k_mutex_lock(&audio_lock, K_FOREVER);
	ctx->microframes = microframes;

	if (terminal == HEADPHONES_OUT_TERMINAL_ID) {
		ctx->headphones_enabled = enabled;
		playback_reset(&ctx->playback);
	} else if (terminal == MICROPHONE_IN_TERMINAL_ID) {
		ctx->microphone_enabled = enabled;
		headset_recording_changed(enabled);
		if (!enabled) {
			clear_pending_mic(ctx);
		}
	}

	/* Also discard queued startup blocks if stopped before I2S START. */
	if (!ctx->headphones_enabled && !ctx->microphone_enabled &&
	    (ctx->i2s_started || ctx->i2s_counter)) {
		reset_audio(ctx, false);
	}
	update_audio_paths(ctx);
	headset_power_streams(ctx->headphones_enabled, ctx->microphone_enabled);
	k_mutex_unlock(&audio_lock);
}

static int nominal_samples_per_sof(struct usb_i2s_ctx *ctx)
{
	if (USBD_SUPPORTS_HIGH_SPEED && ctx->microframes) {
		return HS_SAMPLES_PER_SOF;
	}

	return FS_SAMPLES_PER_SOF;
}

static void *uac2_get_recv_buf(const struct device *dev, uint8_t terminal,
			       uint16_t size, void *user_data)
{
	ARG_UNUSED(dev);
	struct usb_i2s_ctx *ctx = user_data;
	void *buf = NULL;
	int ret;

	if (terminal == HEADPHONES_OUT_TERMINAL_ID && size <= MAX_BLOCK_SIZE) {

		if (!ctx->headphones_enabled) {
			LOG_ERR("Buffer request on disabled terminal");
			return NULL;
		}

		ret = k_mem_slab_alloc(&i2s_tx_slab, &buf, K_NO_WAIT);
		if (ret != 0) {
			buf = NULL;
		}
	}

	return buf;
}

static void uac2_data_recv_cb(const struct device *dev, uint8_t terminal,
			      void *buf, uint16_t size, void *user_data)
{
	struct usb_i2s_ctx *ctx = user_data;

	/* USB completions can bunch up. Only the SOF callback clocks I2S. */
	k_mutex_lock(&audio_lock, K_FOREVER);
	if (!ctx->paused && ctx->headphones_enabled && size) {
		if (size > MAX_BLOCK_SIZE || size % BYTES_PER_SLOT) {
			atomic_inc(&failures);
		} else {
			unsigned frames = size / BYTES_PER_SLOT;

			atomic_add(&out_bytes, size);
			record_peak(&hp_peak, audio_playback_process(buf, frames));
			if (!playback_push(&ctx->playback, buf, frames)) {
				atomic_inc(&fifo_full);
			}
		}
	}
	k_mutex_unlock(&audio_lock);
	k_mem_slab_free(&i2s_tx_slab, buf);
}

static bool queue_i2s(struct usb_i2s_ctx *ctx, unsigned frames)
{
	void *block;

	if (k_mem_slab_alloc(&i2s_tx_slab, &block, K_NO_WAIT)) {
		atomic_inc(&failures);
		return false;
	}
	/* A closed or priming playback FIFO yields silence during capture. */
	if (!playback_render(&ctx->playback, block, frames)) {
		atomic_inc(&fifo_empty);
	}
	atomic_set(&fifo_level, ctx->playback.level);

	if (i2s_write(ctx->i2s_dev, block, frames * BYTES_PER_SLOT) < 0) {
		atomic_inc(&failures);
		k_mem_slab_free(&i2s_tx_slab, block);
		reset_audio(ctx, true);
		return false;
	}
	ctx->i2s_counter++;
	return true;
}

static void uac2_buf_release_cb(const struct device *dev, uint8_t terminal,
				void *buf, void *user_data)
{
	if (terminal == MICROPHONE_IN_TERMINAL_ID) {
		k_mem_slab_free(&usb_in_slab, buf);
	}
}

/* The local I2S/SOF phase servo controls both DMA directions, including
 * playback-only operation. No feedback packets are sent to the host.
 */
static int next_block_frames(struct usb_i2s_ctx *ctx)
{
	int nominal = nominal_samples_per_sof(ctx);
	int offset = feedback_samples_offset(ctx->fb);

	/* The rolling buffers essentially handle controller dead time, i.e.
	 * the buffers are used to prevent overcompensating on feedback offset.
	 * Remove the oldest entry by shifting the values by one bit.
	 */
	ctx->plus_ones <<= 1;
	ctx->minus_ones <<= 1;

	/* At Full-Speed only remember last 8 frames */
	if (!USBD_SUPPORTS_HIGH_SPEED || !ctx->microframes) {
		ctx->plus_ones &= 0x000000FF;
		ctx->minus_ones &= 0x000000FF;
	}

	if ((offset < 0) && (POPCOUNT(ctx->plus_ones) < -offset)) {
		/* I2S buffer starts at least 1 sample before SOF, send nominal
		 * + 1 samples to host in order to shift offset towards 0.
		 */
		ctx->plus_ones |= 1;
		return nominal + 1;
	}

	if ((offset > 0) && (POPCOUNT(ctx->minus_ones) < offset)) {
		/* I2S buffer starts at least 1 sample after SOF, send nominal
		 * - 1 samples to host in order to shift offset towards 0
		 */
		ctx->minus_ones |= 1;
		return nominal - 1;
	}

	/* I2S is either spot on, or the offset is expected to correct soon */
	return nominal;
}

static void process_mic_data(const struct device *dev, struct usb_i2s_ctx *ctx,
			     int samples_to_send)
{
	size_t num_bytes;
	uint8_t *dst, *src;
	uint8_t *mic_buf;
	void *rx_block;
	int ret;
	int mic_samples, rx_samples, leftover_samples;

	/* Full-duplex I2S still produces one RX block per TX block during
	 * playback. Drain it without processing samples or building USB packets.
	 */
	if (!ctx->microphone_enabled) {
		if (i2s_read(ctx->i2s_dev, &rx_block, &num_bytes) == 0) {
			k_mem_slab_free(&i2s_rx_slab, rx_block);
		}
		return;
	}

	if (ctx->pending_mic_samples >= samples_to_send) {
		/* No need to fetch new I2S samples, this happens shortly after
		 * we have "borrowed" samples from next buffer. This is expected
		 * and means that the streams have synchronized.
		 */
		rx_block = NULL;
		rx_samples = 0;
	} else {
		ret = i2s_read(ctx->i2s_dev, &rx_block, &num_bytes);
		if (ret) {
			atomic_inc(&read_wait);
			/* No data available, I2S will restart soon */
			return;
		}

		/* I2S operates on 2 channels (stereo) */
		process_capture_block(rx_block, num_bytes);
		rx_samples = num_bytes / (BYTES_PER_SAMPLE * 2);
	}

	/* Prepare microphone data to send, use pending samples if any */
	src = rx_block;
	if (ctx->pending_mic_buf) {
		mic_buf = ctx->pending_mic_buf;
		mic_samples = ctx->pending_mic_samples;
		dst = &ctx->pending_mic_buf[mic_samples * BYTES_PER_SAMPLE];
	} else if (rx_samples >= 1) {
		/* First sample is already in place */
		mic_buf = rx_block;
		dst = &mic_buf[BYTES_PER_SAMPLE];
		src += 2 * BYTES_PER_SAMPLE;
		mic_samples = 1;
		rx_samples--;
	} else {
		/* Something went horribly wrong, free the buffer and leave */
		k_mem_slab_free(&i2s_rx_slab, rx_block);
		return;
	}

	/* Copy as many samples as possible, stop if mic buffer is ready */
	while ((mic_samples < samples_to_send) && (rx_samples > 0)) {
		memcpy(dst, src, BYTES_PER_SAMPLE);

		dst += BYTES_PER_SAMPLE;
		src += 2 * BYTES_PER_SAMPLE;

		mic_samples++;
		rx_samples--;
	}

	/* Is mic buffer ready to go? */
	if (mic_samples < samples_to_send) {
		/* No, we have to borrow sample from next buffer. This can only
		 * happen if we fully drained current receive buffer.
		 */
		__ASSERT_NO_MSG(rx_samples == 0);

		if (rx_block != mic_buf) {
			/* RX buffer no longer needed, samples are in mic_buf */
			k_mem_slab_free(&i2s_rx_slab, rx_block);
		}

		ret = i2s_read(ctx->i2s_dev, &rx_block, &num_bytes);
		if (ret) {
			atomic_inc(&read_wait);
			/* No data, I2S will likely restart due to error soon */
			ctx->pending_mic_buf = mic_buf;
			ctx->pending_mic_samples = mic_samples;
			return;
		}

		src = rx_block;
		process_capture_block(rx_block, num_bytes);
		rx_samples = num_bytes / (BYTES_PER_SAMPLE * 2);
	}

	/* Copy remaining sample, under normal conditions (i.e. connected to
	 * non-malicious host) this is guaranteed to fully fill mic_buf.
	 */
	while ((mic_samples < samples_to_send) && (rx_samples > 0)) {
		memcpy(dst, src, BYTES_PER_SAMPLE);

		dst += BYTES_PER_SAMPLE;
		src += 2 * BYTES_PER_SAMPLE;

		mic_samples++;
		rx_samples--;
	}

	/* Are we still short on samples? */
	if (mic_samples < samples_to_send) {
		/* The only possibility for this code to execute is that we were
		 * short on samples and the next block (pointed to by rx_block)
		 * did not contain enough samples to fill the gap.
		 */
		__ASSERT_NO_MSG(rx_block != mic_buf);

		/* Bailing out at this point likely leads to faster recovery.
		 * Note that this should never happen during normal operation.
		 */
		ctx->pending_mic_buf = mic_buf;
		ctx->pending_mic_samples = mic_samples;

		/* RX buffer is no longer needed */
		k_mem_slab_free(&i2s_rx_slab, rx_block);
		return;
	}

	/* Handle any potential leftover, start by sanitizing length */
	leftover_samples = mic_samples - samples_to_send + rx_samples;
	if (leftover_samples > (MAX_BLOCK_SIZE / BYTES_PER_SAMPLE)) {
		size_t dropped_samples =
			leftover_samples - (MAX_BLOCK_SIZE / BYTES_PER_SAMPLE);

		LOG_WRN("Too many leftover samples, dropping %d samples",
			dropped_samples);
		if (rx_samples >= dropped_samples) {
			rx_samples -= dropped_samples;
		} else {
			mic_samples -= (dropped_samples - rx_samples);
			rx_samples = 0;
		}

		leftover_samples = (MAX_BLOCK_SIZE / BYTES_PER_SAMPLE);
	}

	if (leftover_samples == 0) {
		/* No leftover samples */
		if ((rx_block != NULL) && (rx_block != mic_buf)) {
			/* All samples were copied, free source buffer */
			k_mem_slab_free(&i2s_rx_slab, rx_block);
		}
		rx_block = NULL;
	} else if ((mic_samples > samples_to_send) ||
		   ((rx_samples > 0) && (rx_block == mic_buf))) {
		/* Leftover samples have to be copied to new buffer */
		ret = k_mem_slab_alloc(&i2s_rx_slab, &rx_block, K_NO_WAIT);
		if (ret != 0) {
			LOG_WRN("Out of memory dropping %d samples",
				leftover_samples);
			mic_samples = samples_to_send;
			rx_samples = 0;
			rx_block = NULL;
		}
	}

	/* At this point rx_block is either
	 *   * NULL if there are no leftover samples, OR
	 *   * src buffer if leftover data can be copied from back to front, OR
	 *   * brand new buffer if there is leftover data in mic buffer.
	 */
	ctx->pending_mic_buf = rx_block;
	ctx->pending_mic_samples = 0;

	/* Copy excess samples from pending mic buf, if any */
	if (mic_samples > samples_to_send) {
		size_t bytes;

		/* Samples in mic buffer are already compacted */
		bytes = (mic_samples - samples_to_send) * BYTES_PER_SAMPLE;
		memcpy(ctx->pending_mic_buf, &mic_buf[samples_to_send * BYTES_PER_SAMPLE], bytes);
		

		ctx->pending_mic_samples = mic_samples - samples_to_send;
		dst = &ctx->pending_mic_buf[bytes];
	} else {
		dst = ctx->pending_mic_buf;
	}

	/* Copy excess samples from src buffer, so we don't lose any */
	while (rx_samples > 0) {
		memcpy(dst, src, BYTES_PER_SAMPLE);

		dst += BYTES_PER_SAMPLE;
		src += 2 * BYTES_PER_SAMPLE;

		ctx->pending_mic_samples++;
		rx_samples--;
	}

	/* Never let the USB host retain an I2S DMA block. */
	void *packet;
	size_t bytes_out = samples_to_send * BYTES_PER_SAMPLE;
	if (k_mem_slab_alloc(&usb_in_slab, &packet, K_NO_WAIT)) {
		atomic_inc(&usb_busy);
		k_mem_slab_free(&i2s_rx_slab, mic_buf);
		return;
	}
	/* Preserve the asynchronous IN packet cadence while muted. */
	if (!dk_mic_ready()) {
		memset(packet, 0, bytes_out);
	} else {
		memcpy(packet, mic_buf, bytes_out);
	}
	k_mem_slab_free(&i2s_rx_slab, mic_buf);
	if (usbd_uac2_send(dev, MICROPHONE_IN_TERMINAL_ID, packet, bytes_out) < 0) {
		atomic_inc(&failures);
		k_mem_slab_free(&usb_in_slab, packet);
	} else {
		atomic_add(&in_bytes, bytes_out);
	}
}

static void uac2_sof_locked(const struct device *dev, void *user_data)
{
	struct usb_i2s_ctx *ctx = user_data;
	int frames = nominal_samples_per_sof(ctx);

	if (!ctx->headphones_enabled && !ctx->microphone_enabled) {
		return;
	}
	if (ctx->paused) {
		/* Optional USB-retained off mode still owes the host IN packets. */
		void *packet;
		size_t len = frames * BYTES_PER_SAMPLE;

		if (ctx->microphone_enabled &&
		    !k_mem_slab_alloc(&usb_in_slab, &packet, K_NO_WAIT)) {
			memset(packet, 0, len);
			if (usbd_uac2_send(dev, MICROPHONE_IN_TERMINAL_ID, packet, len) < 0) {
				k_mem_slab_free(&usb_in_slab, packet);
			}
		}
		return;
	}
	if (ctx->i2s_started) {
		feedback_process(ctx->fb);
		frames = next_block_frames(ctx);
	}
	if (!queue_i2s(ctx, frames)) {
		return;
	}

	/* Prefill the DMA queue with two blocks before starting the clocks. */
	if (!ctx->i2s_started && ctx->i2s_counter >= 2) {
		int rc = i2s_trigger(ctx->i2s_dev, I2S_DIR_BOTH, I2S_TRIGGER_START);
		if (rc) {
			if (atomic_inc(&failures) == 0) LOG_ERR("I2S start %d", rc);
			reset_audio(ctx, false);
			return;
		}
		dk_stream_started();
		ctx->i2s_started = true;
		feedback_start(ctx->fb, ctx->i2s_counter, ctx->microframes);
		ctx->i2s_counter = 0;
	}

	/* Start sending I2S RX data only when there are at least 3 buffers
	 * ready with data. This guarantees that there'll always be a buffer
	 * available from which sample can be borrowed.
	 */
	if (!ctx->rx_started && ctx->i2s_started && ctx->i2s_counter >= 3) {
		ctx->rx_started = true;
	}

	if (ctx->rx_started) {
		process_mic_data(dev, ctx, frames);
	}
}

static void uac2_sof(const struct device *dev, void *user_data)
{
	k_mutex_lock(&audio_lock, K_FOREVER);
	uac2_sof_locked(dev, user_data);
	k_mutex_unlock(&audio_lock);
}

static struct uac2_ops usb_audio_ops = {
	.sof_cb = uac2_sof,
	.terminal_update_cb = uac2_terminal_update_cb,
	.get_recv_buf = uac2_get_recv_buf,
	.data_recv_cb = uac2_data_recv_cb,
	.buf_release_cb = uac2_buf_release_cb,
};

static struct usb_i2s_ctx main_ctx;

void headset_audio_pause(bool paused)
{
	struct usb_i2s_ctx *ctx = &main_ctx;

	k_mutex_lock(&audio_lock, K_FOREVER);
	if (ctx->paused != paused) {
		ctx->paused = paused;
		dk_mic_suspend(paused);
		if (paused && (ctx->i2s_started || ctx->i2s_counter)) {
			reset_audio(ctx, false);
		}
		update_audio_paths(ctx);
	}
	k_mutex_unlock(&audio_lock);
}

static void usb_message(struct usbd_context *const ctx, const struct usbd_msg *const msg)
{
	ARG_UNUSED(ctx);
	switch (msg->type) {
	case USBD_MSG_VBUS_REMOVED:
		headset_recording_changed(false);
		headset_power_suspend(true);
		break;
	case USBD_MSG_SUSPEND:
		headset_power_suspend(true);
		break;
	case USBD_MSG_RESET:
	case USBD_MSG_RESUME:
		/* On reset UAC2 disable has already cleared the stream request. */
		headset_power_suspend(false);
		break;
	default:
		break;
	}
}

static void log_audio_stats(void);

int main(void)
{
	const struct device *dev = DEVICE_DT_GET(DT_NODELABEL(uac2_headset));
	struct usbd_context *sample_usbd;
	struct i2s_config config;
	int ret;

	ret = headset_power_boot();
	if (ret) {
		return ret;
	}
	main_ctx.i2s_dev = DEVICE_DT_GET(DT_NODELABEL(i2s_rxtx));

	if (!device_is_ready(main_ctx.i2s_dev)) {
		printk("%s is not ready\n", main_ctx.i2s_dev->name);
		return 0;
	}

	config.word_size = SAMPLE_BIT_WIDTH;
	config.channels = NUMBER_OF_CHANNELS;
	config.format = I2S_FMT_DATA_FORMAT_I2S;
	config.options = I2S_OPT_BIT_CLK_CONTROLLER | I2S_OPT_FRAME_CLK_CONTROLLER;
	config.frame_clk_freq = SAMPLE_FREQUENCY;
	config.mem_slab = &i2s_tx_slab;
	config.block_size = MAX_BLOCK_SIZE;
	config.timeout = 0;

	ret = i2s_configure(main_ctx.i2s_dev, I2S_DIR_TX, &config);
	if (ret < 0) {
		printk("Failed to configure TX stream: %d\n", ret);
		return 0;
	}

	config.mem_slab = &i2s_rx_slab;
	ret = i2s_configure(main_ctx.i2s_dev, I2S_DIR_RX, &config);
	if (ret < 0) {
		printk("Failed to configure RX stream: %d\n", ret);
		return 0;
	}

	ret = dk_codec_init();
	if (ret) {
		LOG_ERR("Codec failed %d, USB disabled", ret);
		return ret;
	}
	main_ctx.fb = feedback_init();

	usbd_uac2_set_ops(dev, &usb_audio_ops, &main_ctx);

	ret = headset_hid_init();
	if (ret) {
		LOG_ERR("Headset HID initialization failed: %d", ret);
		return ret;
	}

	sample_usbd = sample_usbd_init_device(usb_message);
	if (sample_usbd == NULL) {
		return -ENODEV;
	}

	ret = usbd_enable(sample_usbd);
	if (ret) {
		return ret;
	}

	headset_power_run(sample_usbd, log_audio_stats);
	return 0;
}

static void log_audio_stats(void)
{
	static unsigned int total;
	int out = atomic_set(&out_bytes, 0);
	int in = atomic_set(&in_bytes, 0);
	int err = atomic_set(&failures, 0);
	int busy = atomic_set(&usb_busy, 0);
	int wait = atomic_set(&read_wait, 0);
	int under = atomic_set(&fifo_empty, 0);
	int over = atomic_set(&fifo_full, 0);

	total += err + busy + under + over;
	if (out || under || over) {
		LOG_INF("playback fifo=%d under=%d over=%d",
			(int)atomic_get(&fifo_level), under, over);
	}
	if (out || in || err || busy || wait || under || over) {
		LOG_INF("init=%d RXfree=%u wait=%d busy=%d total=%u",
			dk_clock_calls(), (unsigned)k_mem_slab_num_free_get(&i2s_rx_slab),
			wait, busy, total);
		LOG_INF("OUT=%d IN=%d HP=%d MIC_L=%d MIC_R=%d err=%d",
			out, in, (int)atomic_set(&hp_peak, 0),
			(int)atomic_set(&mic_l, 0), (int)atomic_set(&mic_r, 0), err);
		LOG_INF("MCKFREQ=0x%x RATIO=%u", (unsigned)NRF_I2S0->CONFIG.MCKFREQ,
			(unsigned)NRF_I2S0->CONFIG.RATIO);
	}
}
