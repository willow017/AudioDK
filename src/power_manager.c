#include <zephyr/kernel.h>
#include <zephyr/drivers/gpio.h>
#include <zephyr/logging/log.h>
#include <zephyr/smf.h>
#include <zephyr/pm/device.h>
#include <zephyr/sys/poweroff.h>
#include <zephyr/sys/reboot.h>
#include <hal/nrf_usbreg.h>
#include <helpers/nrfx_reset_reason.h>
#include "power_manager.h"
#include "headset_controls.h"
#include "headset_hid.h"
#include "dk_codec.h"

LOG_MODULE_REGISTER(headset_power, LOG_LEVEL_INF);

static const struct gpio_dt_spec button = GPIO_DT_SPEC_GET(DT_ALIAS(sw2), gpios);
static const struct gpio_dt_spec codec_reset =
	GPIO_DT_SPEC_GET(DT_NODELABEL(cs47l63), reset_gpios);
static atomic_t keep_usb = ATOMIC_INIT(IS_ENABLED(CONFIG_DK_OFF_KEEP_USB));
static atomic_t off = ATOMIC_INIT(1);
static atomic_t streams, suspended, toggle, armed;
static K_SEM_DEFINE(changed, 0, 1);

void headset_power_set_keep_usb(bool keep)
{
	atomic_set(&keep_usb, keep);
}

bool headset_power_keep_usb(void)
{
	return atomic_get(&keep_usb);
}

bool headset_power_off(void)
{
	return atomic_get(&off);
}

bool headset_power_suspended(void)
{
	return atomic_get(&suspended);
}

static bool vbus(void)
{
	return nrf_usbreg_status_get(NRF_USBREGULATOR) & NRF_USBREG_STATUS_VBUSDETECT_MASK;
}

/* Both GPIO key edges and this timeout run on the system workqueue. */
static int64_t pressed_at = -1;

static void request_toggle(void)
{
	pressed_at = -1;
	atomic_set(&toggle, 1);
	k_sem_give(&changed);
}

static void held(struct k_work *work)
{
	if (atomic_get(&armed) && pressed_at >= 0 && gpio_pin_get_dt(&button) > 0) {
		request_toggle();
	}
}

static K_WORK_DELAYABLE_DEFINE(hold, held);

/* The gpio-keys driver debounces both edges, even before USB enumeration. */
void headset_power_key(bool down)
{
	if (!down) {
		k_work_cancel_delayable(&hold);
		if (atomic_get(&armed) && pressed_at >= 0 &&
		    k_uptime_get() - pressed_at >= HEADSET_POWER_HOLD_MS) {
			request_toggle();
		}
		pressed_at = -1;
	} else if (atomic_get(&armed)) {
		pressed_at = k_uptime_get();
		k_work_reschedule(&hold, K_MSEC(HEADSET_POWER_HOLD_MS));
	}
}

void headset_power_streams(bool playback, bool capture)
{
	atomic_set(&streams, playback | (capture << 1));
	k_sem_give(&changed);
}

void headset_power_suspend(bool value)
{
	atomic_set(&suspended, value);
	k_sem_give(&changed);
}

/* This path runs before USB setup on a GPIO/VBUS wake, or after teardown.
 * VBUS can wake the nRF5340. Never start USB just because a charger arrived.
 */
static void wait_for_power_key(bool wait_release)
{
	int64_t start = -1;

	const struct device *console = DEVICE_DT_GET(DT_CHOSEN(zephyr_console));

	if (gpio_pin_configure_dt(&codec_reset, GPIO_OUTPUT_ACTIVE)) {
		LOG_ERR("Could not hold codec in reset");
	}
	for (;;) {
		int pressed = gpio_pin_get_dt(&button);

		if (pressed > 0 && !wait_release) {
			if (start < 0) {
				start = k_uptime_get();
			}
			if (k_uptime_get() - start >= HEADSET_POWER_HOLD_MS) {
				return;
			}
		} else if (!pressed) {
			start = -1;
			wait_release = false;
			if (!vbus()) {
				/* Avoid a level-triggered IRQ storm between arming SENSE
				 * and System OFF. A new press at this point wakes the SoC.
				 */
				int pm = pm_device_action_run(console, PM_DEVICE_ACTION_SUSPEND);
				unsigned int key = irq_lock();
				int rc = gpio_pin_interrupt_configure_dt(&button,
									 GPIO_INT_LEVEL_ACTIVE);
				if (!rc && !vbus()) {
					sys_poweroff();
				}
				gpio_pin_interrupt_configure_dt(&button, GPIO_INT_EDGE_BOTH);
				irq_unlock(key);
				if (!pm) {
					pm_device_action_run(console, PM_DEVICE_ACTION_RESUME);
				}
				if (rc) {
					LOG_ERR("Button3 wake setup failed: %d", rc);
				}
			}
		}
		k_sleep(K_MSEC(pressed > 0 ? 10 : 50));
	}
}

int headset_power_boot(void)
{
	uint32_t wake = nrfx_reset_reason_get() &
		(NRFX_RESET_REASON_OFF_MASK | NRFX_RESET_REASON_VBUS_MASK);

	if (!gpio_is_ready_dt(&button) || !gpio_is_ready_dt(&codec_reset)) {
		return -ENODEV;
	}
	if (wake) {
		nrfx_reset_reason_clear(wake);
		wait_for_power_key(false);
	}
	atomic_clear(&off);
	return 0;
}

enum state { PWR_STANDBY, PWR_ACTIVE, PWR_SUSPEND, PWR_SHUTDOWN, PWR_USB_OFF, PWR_CHARGE };
static struct {
	struct smf_ctx ctx;
	struct usbd_context *usb;
	enum state state;
} power;
static const struct smf_state states[];

static void transition(enum state next)
{
	power.state = next;
	smf_set_state(SMF_CTX(&power), &states[next]);
	k_sem_give(&changed);
}

static enum state target(void)
{
	if (headset_power_suspended()) {
		return PWR_SUSPEND;
	}
	return atomic_get(&streams) ? PWR_ACTIVE : PWR_STANDBY;
}

static void online(void *obj)
{
	headset_audio_pause(power.state == PWR_SUSPEND);
	headset_hid_refresh();
	LOG_INF("Power %s", power.state == PWR_ACTIVE ? "active" :
		power.state == PWR_SUSPEND ? "suspend" : "standby");
}

static enum smf_state_result running(void *obj)
{
	enum state next = target();

	if (atomic_clear(&toggle)) {
		transition(PWR_SHUTDOWN);
	} else if (next != power.state) {
		transition(next);
	}
	return SMF_EVENT_HANDLED;
}

static enum smf_state_result shutdown_run(void *obj)
{
	atomic_set(&off, 1);
	headset_hid_refresh();
	headset_audio_pause(true);
	transition(headset_power_keep_usb() && vbus() ? PWR_USB_OFF : PWR_CHARGE);
	return SMF_EVENT_HANDLED;
}

static enum smf_state_result retained(void *obj)
{
	if (!vbus()) {
		transition(PWR_CHARGE);
	} else if (atomic_clear(&toggle)) {
		/* Wait for the HID thread to reconcile the latest host mute. */
		dk_mic_mute(true);
		atomic_clear(&off);
		transition(target());
	}
	return SMF_EVENT_HANDLED;
}

static enum smf_state_result charge_only(void *obj)
{
	atomic_clear(&armed);
	k_work_cancel_delayable(&hold);
	int rc = usbd_disable(power.usb);

	if (rc) {
		LOG_ERR("USB disable failed: %d", rc);
	}
	usbd_shutdown(power.usb);
	dk_codec_shutdown();
	LOG_INF("USB disconnected, charge only until VBUS removal");
	wait_for_power_key(true);
	/* USB classes and codec were torn down. Boot with fresh driver state. */
	sys_reboot(SYS_REBOOT_COLD);
	return SMF_EVENT_HANDLED;
}

static const struct smf_state states[] = {
	[PWR_STANDBY] = SMF_CREATE_STATE(online, running, NULL, NULL, NULL),
	[PWR_ACTIVE] = SMF_CREATE_STATE(online, running, NULL, NULL, NULL),
	[PWR_SUSPEND] = SMF_CREATE_STATE(online, running, NULL, NULL, NULL),
	[PWR_SHUTDOWN] = SMF_CREATE_STATE(NULL, shutdown_run, NULL, NULL, NULL),
	[PWR_USB_OFF] = SMF_CREATE_STATE(NULL, retained, NULL, NULL, NULL),
	[PWR_CHARGE] = SMF_CREATE_STATE(NULL, charge_only, NULL, NULL, NULL),
};

void headset_power_run(struct usbd_context *usb, void (*stats)(void))
{
	power.usb = usb;
	power.state = target();
	smf_set_initial(SMF_CTX(&power), &states[power.state]);
	atomic_set(&armed, 1);
	int64_t next = k_uptime_get() + 1000;

	for (;;) {
		k_sem_take(&changed, K_TIMEOUT_ABS_MS(next));
		smf_run_state(SMF_CTX(&power));
		if (k_uptime_get() >= next) {
			if (!headset_power_off()) {
				stats();
			}
			next = k_uptime_get() + 1000;
		}
	}
}
