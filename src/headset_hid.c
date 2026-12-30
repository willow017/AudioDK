#include <errno.h>
#include <zephyr/kernel.h>
#include <zephyr/drivers/gpio.h>
#include <zephyr/input/input.h>
#include <zephyr/logging/log.h>
#include <zephyr/sys/byteorder.h>
#include <zephyr/usb/usbd.h>
#include <zephyr/usb/class/usbd_hid.h>

#include "dk_codec.h"
#include "power_manager.h"
#include "headset_hid.h"
#include "headset_hid_desc.h"

LOG_MODULE_REGISTER(headset, LOG_LEVEL_INF);

static const struct device *const hid = DEVICE_DT_GET(DT_NODELABEL(headset_hid));
static const struct gpio_dt_spec rgb[] = {
	GPIO_DT_SPEC_GET(DT_NODELABEL(rgb2_red), gpios),
	GPIO_DT_SPEC_GET(DT_NODELABEL(rgb2_green), gpios),
	GPIO_DT_SPEC_GET(DT_NODELABEL(rgb2_blue), gpios),
};

enum event_type { LINK, KEY_EDGE, STATUS, RECORDING };
struct event {
	int64_t time;
	atomic_val_t session;
	atomic_val_t recording;
	enum event_type type;
	uint16_t value;
	enum button key;
};

struct message {
	atomic_val_t session;
	uint16_t value;
	uint8_t id;
};

K_MSGQ_DEFINE(events, sizeof(struct event), 32, 4);
K_MSGQ_DEFINE(reports, sizeof(struct message), 16, 4);
UDC_STATIC_BUF_DEFINE(wire, 3);

/* Odd sessions are configured. Invalidate queued events across USB resets. */
static atomic_t session, host_leds, phone, overflow;
/* Odd while UAC2 recording is open. Distinguish rapid stop/start cycles. */
static atomic_t recording;
static atomic_t idle_ms[PHONE + 1];
static atomic_val_t control_session;

static void show_status(const struct headset *h, int64_t now);
static K_MUTEX_DEFINE(led_lock);

static void post(struct event e)
{
	e.time = k_uptime_get();
	e.session = atomic_get(&session);
	if (k_msgq_put(&events, &e, K_NO_WAIT)) {
		atomic_set(&overflow, 1);
	}
}

void headset_hid_refresh(void)
{
	/* GPIO output levels are retained in System OFF. Do not depend on the
	 * lower-priority control thread getting another timeslice before sleep.
	 */
	if (headset_power_off()) {
		show_status(NULL, 0);
	}
	post((struct event){.type = LINK});
}

void headset_recording_changed(bool active)
{
	dk_mic_stream(active);
	if (active != (bool)(atomic_get(&recording) & 1)) {
		atomic_inc(&recording);
		post((struct event){.type = RECORDING});
	}
}

static void on_input(struct input_event *evt, void *user_data)
{
	struct event e = {.type = KEY_EDGE, .value = evt->value != 0};

	if (evt->type != INPUT_EV_KEY) {
		return;
	}
	if (evt->code == INPUT_KEY_3) {
		headset_power_key(e.value);
	}
	if (headset_power_off() || !(atomic_get(&session) & 1)) {
		return;
	}
	switch (evt->code) {
	case INPUT_KEY_VOLUMEDOWN: e.key = DOWN_KEY; break;
	case INPUT_KEY_VOLUMEUP: e.key = UP_KEY; break;
	case INPUT_KEY_3: e.key = MEDIA_KEY; break;
	case INPUT_KEY_4:
		e.recording = atomic_get(&recording);
		if (!(e.recording & 1)) {
			return;
		}
		e.key = MIC_KEY;
		break;
	case INPUT_KEY_5: e.key = CALL_KEY; break;
	default: return;
	}
	post(e);
}

INPUT_CALLBACK_DEFINE(DEVICE_DT_GET(DT_PATH(buttons)), on_input, NULL);

static void on_ready(const struct device *dev, bool ready)
{
	if (ready != (bool)(atomic_get(&session) & 1)) {
		atomic_inc(&session);
		atomic_clear(&host_leds);
		atomic_clear(&phone);
		for (int i = 1; i <= PHONE; i++) {
			atomic_clear(&idle_ms[i]);
		}
		post((struct event){.type = LINK});
		LOG_INF("HID %s", ready ? "ready" : "disconnected");
	}
}

static int get_report(const struct device *dev, uint8_t type, uint8_t id,
		      uint16_t len, uint8_t *buf)
{
	uint16_t value = 0;

	if (type == HID_REPORT_TYPE_OUTPUT && id == PHONE) {
		value = atomic_get(&host_leds);
	} else if (type == HID_REPORT_TYPE_INPUT && id == PHONE) {
		value = atomic_get(&phone);
	} else if (type != HID_REPORT_TYPE_INPUT || id != CONSUMER) {
		return -ENOTSUP;
	}
	uint8_t data[3] = {id};

	sys_put_le16(value, &data[1]);
	len = MIN(len, sizeof(data));
	memcpy(buf, data, len);
	return len;
}

static int set_report(const struct device *dev, uint8_t type, uint8_t id,
		      uint16_t len, const uint8_t *buf)
{
	if (type != HID_REPORT_TYPE_OUTPUT || id != PHONE) {
		return -ENOTSUP;
	}
	/* EP0 carries the ID in wValue. Accept hosts also prefixing the data. */
	if (len == 3 && buf[0] == id) {
		buf++;
	} else if (len != 2) {
		return -EINVAL;
	}
	uint16_t leds = sys_get_le16(buf) & 0x7f;

	atomic_set(&host_leds, leds);
	post((struct event){.type = STATUS, .value = leds});
	return 0;
}

static void set_idle(const struct device *dev, uint8_t id, uint32_t duration)
{
	for (int i = 1; i <= PHONE; i++) {
		if (!id || i == id) {
			atomic_set(&idle_ms[i], duration);
		}
	}
	/* Wake a sleeping transmitter to recalculate its deadline. */
	struct message wake = {0};
	k_msgq_put(&reports, &wake, K_NO_WAIT);
}

static uint32_t get_idle(const struct device *dev, uint8_t id)
{
	return id <= PHONE ? atomic_get(&idle_ms[id]) : 0;
}

static const struct hid_device_ops ops = {
	.iface_ready = on_ready,
	.get_report = get_report,
	.set_report = set_report,
	.get_idle = get_idle,
	.set_idle = set_idle,
};

bool headset_send(enum report_id id, uint16_t value)
{
	struct message msg = {control_session, value, id};

	if (headset_power_off()) {
		return false;
	}
	if (k_msgq_put(&reports, &msg, K_NO_WAIT)) {
		LOG_WRN("HID report queue full");
		return false;
	}
	return true;
}

/* Only this thread uses the aligned buffer. The SDK waits for completion
 * when input_report_done is omitted, so neither USB nor audio callbacks wait.
 */
static void transmit(atomic_val_t link, uint8_t id, uint16_t value)
{
	wire[0] = id;
	sys_put_le16(value, &wire[1]);
	for (int attempt = 0; attempt < 3 && link == atomic_get(&session); attempt++) {
		int rc = hid_device_submit_report(hid, 3, wire);

		if (!rc) {
			return;
		}
		if (attempt == 2) {
			LOG_WRN("HID report %u failed: %d", id, rc);
			return;
		}
		k_msleep(2);
	}
}

static void tx_thread(void *a, void *b, void *c)
{
	int64_t last[PHONE + 1] = {0};
	struct message msg;
	k_timeout_t wait = K_FOREVER;

	for (;;) {
		if (k_msgq_get(&reports, &msg, wait) == 0 && msg.id &&
		    msg.session == atomic_get(&session) && !headset_power_off()) {
			uint16_t release = headset_release(msg.id, msg.value);

			if (msg.id == PHONE) {
				LOG_INF("Phone IN 02 %02x %02x", msg.value & 0xff, msg.value >> 8);
			}
			transmit(msg.session, msg.id, msg.value);
			if (release != msg.value) {
				transmit(msg.session, msg.id, release);
			}
			last[msg.id] = k_uptime_get();
		}

		atomic_val_t link = atomic_get(&session);
		wait = K_FOREVER;
		if (!(link & 1)) {
			continue;
		}
		int64_t next = INT64_MAX;
		for (int id = 1; id <= PHONE; id++) {
			int rate = atomic_get(&idle_ms[id]);

			if (!rate) {
				continue;
			}
			if (k_uptime_get() - last[id] >= rate) {
				/* Idle reports must never repeat an action command. */
				transmit(link, id, id == PHONE ? atomic_get(&phone) : 0);
				last[id] = k_uptime_get();
			}
			next = MIN(next, last[id] + rate);
		}
		if (next != INT64_MAX) {
			wait = K_MSEC(MAX(1, next - k_uptime_get()));
		}
	}
}

static void show_status(const struct headset *h, int64_t now)
{
	static int previous = -1;
	int color = 0;

	k_mutex_lock(&led_lock, K_FOREVER);
	if (h && (control_session & 1) && !headset_power_off() &&
	    !headset_power_suspended()) {
		if (headset_muted(h)) {
			color = 1;
		} else if (h->pending) {
			color = (now / 125) % 2 ? 3 : 0;
		} else if (h->call == HELD) {
			color = (now / 500) % 2 ? 3 : 0;
		} else if (h->call == RINGING) {
			color = (now / 200) % 2 ? 2 : 0;
		} else {
			color = h->call == ACTIVE ? 2 : 4;
		}
	}
	if (color != previous) {
		for (int i = 0; i < ARRAY_SIZE(rgb); i++) {
			gpio_pin_set_dt(&rgb[i], !!(color & BIT(i)));
		}
		previous = color;
	}
	k_mutex_unlock(&led_lock);
}

static void control_thread(void *a, void *b, void *c)
{
	struct headset h = {0};
	atomic_val_t last_recording = 0;
	struct event e;
	k_timeout_t wait = K_FOREVER;

	for (;;) {
		bool received = k_msgq_get(&events, &e, wait) == 0;
		atomic_val_t current = atomic_get(&session);
		int64_t now = k_uptime_get();

		if (headset_power_off()) {
			control_session = -1;
			h = (struct headset){.local_mute = h.local_mute};
			atomic_clear(&phone);
			show_status(&h, now);
			wait = K_FOREVER;
			continue;
		}
		if (atomic_clear(&overflow)) {
			k_msgq_purge(&events);
			received = false;
			control_session = -1;
			LOG_WRN("Resetting gestures after input queue overflow");
		}
		if (control_session != current) {
			/* Cancel stale gestures, including repeats with a lost release. */
			control_session = current;
			h = (struct headset){.local_mute = h.local_mute};
			headset_host_status(&h, atomic_get(&host_leds));
		}
		/* Reconcile even if the queue overflowed or a stop/start was coalesced. */
		atomic_val_t generation = atomic_get(&recording);

		if (generation != last_recording) {
			headset_recording(&h, false);
			last_recording = generation;
		}
		headset_recording(&h, generation & 1);
		if (received && e.session == current && e.type == STATUS) {
			headset_host_status(&h, e.value);
			headset_tick(&h, e.time);
			LOG_INF("Host LEDs 0x%02x", e.value);
		} else if (received && e.session == current && e.type == KEY_EDGE) {
			headset_tick(&h, e.time);
			if (e.key != MIC_KEY || e.recording == generation) {
				headset_key(&h, e.key, e.value, e.time);
			}
		} else {
			headset_tick(&h, now);
		}
		dk_mic_mute(headset_muted(&h));
		atomic_set(&phone, headset_phone_bits(&h));
		show_status(&h, now);
		bool timed = h.pending || h.second_click_until ||
			     h.call == RINGING || h.call == HELD;
		for (int i = 0; i < BUTTON_COUNT; ++i) {
			timed |= h.deadline[i] != 0;
		}
		wait = timed ? K_MSEC(10) : K_FOREVER;
	}
}

K_THREAD_DEFINE(headset_tx, 1536, tx_thread, NULL, NULL, NULL, 8, 0, 0);
K_THREAD_DEFINE(headset_ctl, 2048, control_thread, NULL, NULL, NULL, 7, 0, 0);

int headset_hid_init(void)
{
	if (!device_is_ready(hid) || !device_is_ready(DEVICE_DT_GET(DT_PATH(buttons)))) {
		return -ENODEV;
	}
	for (int i = 0; i < ARRAY_SIZE(rgb); i++) {
		if (!gpio_is_ready_dt(&rgb[i])) {
			return -ENODEV;
		}
		int rc = gpio_pin_configure_dt(&rgb[i], GPIO_OUTPUT_INACTIVE);
		if (rc) {
			return rc;
		}
	}
	return hid_device_register(hid, headset_descriptor, sizeof(headset_descriptor), &ops);
}
