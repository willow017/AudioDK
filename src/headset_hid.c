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

static void update_status_leds(const struct headset *headset, int64_t now_ms);
static K_MUTEX_DEFINE(led_lock);

static void post_control_event(struct event control_event)
{
	control_event.time = k_uptime_get();
	control_event.session = atomic_get(&session);
	if (k_msgq_put(&events, &control_event, K_NO_WAIT)) {
		atomic_set(&overflow, 1);
	}
}

void headset_hid_refresh(void)
{
	/* GPIO output levels are retained in System OFF. Do not depend on the
	 * lower-priority control thread getting another timeslice before sleep.
	 */
	if (headset_power_off()) {
		update_status_leds(NULL, 0);
	}
	post_control_event((struct event){.type = LINK});
}

void headset_recording_changed(bool active)
{
	dk_mic_stream(active);
	if (active != (bool)(atomic_get(&recording) & 1)) {
		atomic_inc(&recording);
		post_control_event((struct event){.type = RECORDING});
	}
}

static void on_button_event(struct input_event *input_event, void *user_data)
{
	struct event control_event = {.type = KEY_EDGE, .value = input_event->value != 0};

	if (input_event->type != INPUT_EV_KEY) {
		return;
	}
	if (input_event->code == INPUT_KEY_3) {
		headset_power_key(control_event.value);
	}
	if (headset_power_off() || !(atomic_get(&session) & 1)) {
		return;
	}
	switch (input_event->code) {
	case INPUT_KEY_VOLUMEDOWN: control_event.key = DOWN_KEY; break;
	case INPUT_KEY_VOLUMEUP: control_event.key = UP_KEY; break;
	case INPUT_KEY_3: control_event.key = MEDIA_KEY; break;
	case INPUT_KEY_4:
		control_event.recording = atomic_get(&recording);
		if (!(control_event.recording & 1)) {
			return;
		}
		control_event.key = MIC_KEY;
		break;
	case INPUT_KEY_5: control_event.key = CALL_KEY; break;
	default: return;
	}
	post_control_event(control_event);
}

INPUT_CALLBACK_DEFINE(DEVICE_DT_GET(DT_PATH(buttons)), on_button_event, NULL);

static void on_hid_ready(const struct device *dev, bool ready)
{
	if (ready != (bool)(atomic_get(&session) & 1)) {
		atomic_inc(&session);
		atomic_clear(&host_leds);
		atomic_clear(&phone);
		for (int report_index = 1; report_index <= PHONE; report_index++) {
			atomic_clear(&idle_ms[report_index]);
		}
		post_control_event((struct event){.type = LINK});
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
	post_control_event((struct event){.type = STATUS, .value = leds});
	return 0;
}

static void set_idle(const struct device *dev, uint8_t id, uint32_t duration)
{
	for (int report_index = 1; report_index <= PHONE; report_index++) {
		if (!id || report_index == id) {
			atomic_set(&idle_ms[report_index], duration);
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
	.iface_ready = on_hid_ready,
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
static void send_hid_report(atomic_val_t link_session, uint8_t id, uint16_t value)
{
	wire[0] = id;
	sys_put_le16(value, &wire[1]);
	for (int attempt = 0; attempt < 3 && link_session == atomic_get(&session); attempt++) {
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

static void hid_tx_thread(void *unused_arg1, void *unused_arg2, void *unused_arg3)
{
	int64_t last_sent_ms[PHONE + 1] = {0};
	struct message msg;
	k_timeout_t wait = K_FOREVER;

	for (;;) {
		if (k_msgq_get(&reports, &msg, wait) == 0 && msg.id &&
		    msg.session == atomic_get(&session) && !headset_power_off()) {
			uint16_t release = headset_release(msg.id, msg.value);

			if (msg.id == PHONE) {
				LOG_INF("Phone IN 02 %02x %02x", msg.value & 0xff, msg.value >> 8);
			}
			send_hid_report(msg.session, msg.id, msg.value);
			if (release != msg.value) {
				send_hid_report(msg.session, msg.id, release);
			}
			last_sent_ms[msg.id] = k_uptime_get();
		}

		atomic_val_t link_session = atomic_get(&session);
		wait = K_FOREVER;
		if (!(link_session & 1)) {
			continue;
		}
		int64_t next_deadline_ms = INT64_MAX;
		for (int id = 1; id <= PHONE; id++) {
			int idle_period_ms = atomic_get(&idle_ms[id]);

			if (!idle_period_ms) {
				continue;
			}
			if (k_uptime_get() - last_sent_ms[id] >= idle_period_ms) {
				/* Idle reports must never repeat an action command. */
				send_hid_report(link_session, id, id == PHONE ? atomic_get(&phone) : 0);
				last_sent_ms[id] = k_uptime_get();
			}
			next_deadline_ms = MIN(next_deadline_ms, last_sent_ms[id] + idle_period_ms);
		}
		if (next_deadline_ms != INT64_MAX) {
			wait = K_MSEC(MAX(1, next_deadline_ms - k_uptime_get()));
		}
	}
}

static void update_status_leds(const struct headset *headset, int64_t now_ms)
{
	static int previous = -1;
	int color = 0;

	k_mutex_lock(&led_lock, K_FOREVER);
	if (headset && (control_session & 1) && !headset_power_off() &&
	    !headset_power_suspended()) {
		if (headset_muted(headset)) {
			color = 1;
		} else if (headset->pending) {
			color = (now_ms / 125) % 2 ? 3 : 0;
		} else if (headset->call == HELD) {
			color = (now_ms / 500) % 2 ? 3 : 0;
		} else if (headset->call == RINGING) {
			color = (now_ms / 200) % 2 ? 2 : 0;
		} else {
			color = headset->call == ACTIVE ? 2 : 4;
		}
	}
	if (color != previous) {
		for (int color_index = 0; color_index < ARRAY_SIZE(rgb); color_index++) {
			gpio_pin_set_dt(&rgb[color_index], !!(color & BIT(color_index)));
		}
		previous = color;
	}
	k_mutex_unlock(&led_lock);
}

static void headset_control_thread(void *unused_arg1, void *unused_arg2, void *unused_arg3)
{
	struct headset headset = {0};
	atomic_val_t last_recording = 0;
	struct event control_event;
	k_timeout_t wait = K_FOREVER;

	for (;;) {
		bool received = k_msgq_get(&events, &control_event, wait) == 0;
		atomic_val_t current_session = atomic_get(&session);
		int64_t now_ms = k_uptime_get();

		if (headset_power_off()) {
			control_session = -1;
			headset = (struct headset){.local_mute = headset.local_mute};
			atomic_clear(&phone);
			update_status_leds(&headset, now_ms);
			wait = K_FOREVER;
			continue;
		}
		if (atomic_clear(&overflow)) {
			k_msgq_purge(&events);
			received = false;
			control_session = -1;
			LOG_WRN("Resetting gestures after input queue overflow");
		}
		if (control_session != current_session) {
			/* Cancel stale gestures, including repeats with a lost release. */
			control_session = current_session;
			headset = (struct headset){.local_mute = headset.local_mute};
			headset_host_status(&headset, atomic_get(&host_leds));
		}
		/* Reconcile even if the queue overflowed or a stop/start was coalesced. */
		atomic_val_t recording_session = atomic_get(&recording);

		if (recording_session != last_recording) {
			headset_recording(&headset, false);
			last_recording = recording_session;
		}
		headset_recording(&headset, recording_session & 1);
		if (received && control_event.session == current_session && control_event.type == STATUS) {
			headset_host_status(&headset, control_event.value);
			headset_tick(&headset, control_event.time);
			LOG_INF("Host LEDs 0x%02x", control_event.value);
		} else if (received && control_event.session == current_session && control_event.type == KEY_EDGE) {
			headset_tick(&headset, control_event.time);
			if (control_event.key != MIC_KEY || control_event.recording == recording_session) {
				headset_key(&headset, control_event.key, control_event.value, control_event.time);
			}
		} else {
			headset_tick(&headset, now_ms);
		}
		dk_mic_mute(headset_muted(&headset));
		atomic_set(&phone, headset_phone_bits(&headset));
		update_status_leds(&headset, now_ms);
		bool needs_tick = headset.pending || headset.second_click_until ||
			     headset.call == RINGING || headset.call == HELD;
		for (int button_index = 0; button_index < BUTTON_COUNT; ++button_index) {
			needs_tick |= headset.deadline[button_index] != 0;
		}
		wait = needs_tick ? K_MSEC(10) : K_FOREVER;
	}
}

K_THREAD_DEFINE(headset_tx, 1536, hid_tx_thread, NULL, NULL, NULL, 8, 0, 0);
K_THREAD_DEFINE(headset_ctl, 2048, headset_control_thread, NULL, NULL, NULL, 7, 0, 0);

int headset_hid_init(void)
{
	if (!device_is_ready(hid) || !device_is_ready(DEVICE_DT_GET(DT_PATH(buttons)))) {
		return -ENODEV;
	}
	for (int color_index = 0; color_index < ARRAY_SIZE(rgb); color_index++) {
		if (!gpio_is_ready_dt(&rgb[color_index])) {
			return -ENODEV;
		}
		int rc = gpio_pin_configure_dt(&rgb[color_index], GPIO_OUTPUT_INACTIVE);
		if (rc) {
			return rc;
		}
	}
	return hid_device_register(hid, headset_descriptor, sizeof(headset_descriptor), &ops);
}
