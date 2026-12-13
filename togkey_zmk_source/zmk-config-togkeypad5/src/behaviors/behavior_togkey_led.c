#define DT_DRV_COMPAT zmk_behavior_togkey_led

#include <zephyr/device.h>
#include <zephyr/kernel.h>
#include <zephyr/drivers/led_strip.h>
#include <zephyr/settings/settings.h>
#include <drivers/behavior.h>
#include <zmk/rgb_underglow.h>
#include <zmk/event_manager.h>
#include <zmk/events/layer_state_changed.h>
#include <zmk/events/ble_active_profile_changed.h>
#include <zmk/events/activity_state_changed.h>
#include <zmk/activity.h>
#include <zmk/keymap.h>
#include <zmk/ble.h>

#define STRIP_NODE DT_CHOSEN(zmk_underglow)

// Tunable Variables
#define BT_LAYER             1
#define BT_LAYER_TIMEOUT_MS  (1 * 60 * 1000)
#define PAIR_DONE_DELAY_MS   1500   /* pause after connecting, before leaving the BT layer */
#define NUM_PIXELS           DT_PROP(STRIP_NODE, chain_length) /* read from the board definition */
#define BACKLIGHT_BRIGHTNESS 40     /* constant backlight, percent. Higher = shorter battery life */
#define DOUBLE_TAP_MS        500    /* max time between the two taps of the bottom 3 keys */
#define BOOT_DELAY_MS        500    /* wait for ZMK to load settings before taking over the strip */
#define BOOT_BLINK_MS        250    /* lit time of each power-on blink */
#define BOOT_FADE_MS         600    /* fade-out time of each power-on blink */
#define BOOT_BRIGHTNESS      90
#define BREATHE_PERIOD_MS    1200   /* BT layer: one breath */
#define BREATHE_MAX_PCT      90     /* BT layer: peak brightness of a breath */
#define CONNECTED_PCT        50     /* BT layer: solid brightness once connected */

static bool led_off;
static int64_t boot_start = -1;  /* start of the power-on cue */
static int64_t last_tap;         /* time of the first tap of a possible double tap */
static uint8_t last_profile;     /* used on the BT layer to spot a new connection */
static bool last_connected;
static int64_t breathe_start;    /* breathing restarts from dark at this time */
static uint8_t flash_steps;      /* on/off steps left in the blink effect */
static uint16_t flash_period_ms;

void togkey_led_flash(uint8_t blinks, uint16_t period_ms);

static const struct device *strip = DEVICE_DT_GET(STRIP_NODE);

// Persistent LED Toggle Flag
static int togkey_set(const char *name, size_t len,
                      settings_read_cb read_cb, void *cb_arg) {
    if (settings_name_steq(name, "led_off", NULL)) {
        if (len != sizeof(led_off)) {
            return -EINVAL;
        }
        return read_cb(cb_arg, &led_off, sizeof(led_off)) >= 0 ? 0 : -EIO;
    }
    return -ENOENT;
}
SETTINGS_STATIC_HANDLER_DEFINE(togkey, "togkey", NULL, togkey_set, NULL, NULL);

// LED Colors
static void fill(struct led_rgb color) {
    struct led_rgb px[NUM_PIXELS]; 

    for (int i = 0; i < NUM_PIXELS; i++) {
        px[i] = color;
    }
    led_strip_update_rgb(strip, px, NUM_PIXELS);
}

static void fill_white(uint8_t percent) {
    uint8_t level = percent * 255 / 100;

    fill((struct led_rgb){.r = level, .g = level, .b = level});
}

/* Brightness of the two-blink power-on cue, or -1 once it has finished */
static int boot_brightness(int64_t now) {
    const int64_t cycle = BOOT_BLINK_MS + BOOT_FADE_MS;

    if (boot_start < 0 || now - boot_start >= 2 * cycle) {
        return -1;
    }
    int64_t t = (now - boot_start) % cycle;
    if (t < BOOT_BLINK_MS) {
        return BOOT_BRIGHTNESS;
    }
    uint32_t r = (uint32_t)((cycle - t) * 1000 / BOOT_FADE_MS); /* 0..1000 */
    return (BOOT_BRIGHTNESS * (r * r / 1000)) / 1000;
}

/* Blue at the given brightness (percent) */
static void fill_blue(uint8_t percent) {
    uint8_t level = percent * 255 / 100;

    fill((struct led_rgb){.r = 0, .g = level / 4, .b = level});
}

/* Draws the power-on cue, then blue on the BT layer or the steady backlight elsewhere */
static void led_update(struct k_work *work);
static K_WORK_DELAYABLE_DEFINE(led_work, led_update);

static void led_update(struct k_work *work) {
    if (!device_is_ready(strip)) {
        return;
    }

    if (flash_steps > 0) {
        return; /* the blink effect owns the strip and calls back here when done */
    }

    int boot = boot_brightness(k_uptime_get());
    if (boot >= 0) {
        fill_white(boot);
        k_work_reschedule(&led_work, K_MSEC(33));
        return;
    }
    if (zmk_keymap_layer_active(BT_LAYER)) {
        /* fades from off to the peak and back; squared so it looks smooth to the eye.
         * Shows even if the backlight is off. */
        uint32_t phase = (uint32_t)((k_uptime_get() - breathe_start) % BREATHE_PERIOD_MS);
        uint32_t half = BREATHE_PERIOD_MS / 2;
        uint32_t tri = (phase < half ? phase : BREATHE_PERIOD_MS - phase) * 1000 / half;

        /* solid when the active profile is connected, breathing when it is not */
        fill_blue(zmk_ble_active_profile_is_connected()
                      ? CONNECTED_PCT
                      : (BREATHE_MAX_PCT * (tri * tri / 1000)) / 1000);
        k_work_reschedule(&led_work, K_MSEC(33));
        return;
    }
    /* dark when toggled off, or after CONFIG_ZMK_IDLE_TIMEOUT (default 30 s) with no key press */
    bool idle = zmk_activity_get_state() != ZMK_ACTIVITY_ACTIVE;
    fill_white(led_off || idle ? 0 : BACKLIGHT_BRIGHTNESS);
}
 
// Blink Effects 
static void flash_step(struct k_work *work);
static K_WORK_DELAYABLE_DEFINE(flash_work, flash_step);

static void flash_step(struct k_work *work) {
    if (flash_steps == 0) {
        breathe_start = k_uptime_get();
        k_work_reschedule(&led_work, K_NO_WAIT); /* back to the normal display */
        return;
    }
    flash_steps--;
    fill_blue(flash_steps % 2 ? 50 : 0); /* lit on odd counts, dark on even */
    k_work_reschedule(&flash_work, K_MSEC(flash_period_ms));
}

void togkey_led_flash(uint8_t blinks, uint16_t period_ms) {
    flash_steps = blinks * 2;
    flash_period_ms = period_ms;
    k_work_reschedule(&flash_work, K_NO_WAIT);
}

//Runs After ZMK Startup
static void apply_state(struct k_work *work) {
    zmk_rgb_underglow_off(); 
    boot_start = k_uptime_get(); 
    k_work_reschedule(&led_work, K_MSEC(33));
}
static K_WORK_DELAYABLE_DEFINE(apply_work, apply_state);

static int togkey_led_init(void) {
    k_work_schedule(&apply_work, K_MSEC(BOOT_DELAY_MS));
    return 0;
}
SYS_INIT(togkey_led_init, APPLICATION, CONFIG_APPLICATION_INIT_PRIORITY);

// Bluetooth Layer Behavior
static void bt_exit(struct k_work *work) {
    if (zmk_keymap_layer_active(BT_LAYER)) {
        zmk_keymap_layer_to(0);
    }
}
static K_WORK_DELAYABLE_DEFINE(bt_timeout_work, bt_exit);
static K_WORK_DELAYABLE_DEFINE(bt_done_work, bt_exit);

static int state_listener(const zmk_event_t *eh) {
    const struct zmk_layer_state_changed *lev = as_zmk_layer_state_changed(eh);
    if (lev != NULL && lev->layer == BT_LAYER) {
        if (lev->state) {
            last_profile = zmk_ble_active_profile_index();
            last_connected = zmk_ble_active_profile_is_connected();
            breathe_start = k_uptime_get();
            k_work_reschedule(&bt_timeout_work, K_MSEC(BT_LAYER_TIMEOUT_MS));
        } else {
            k_work_cancel_delayable(&bt_timeout_work);
            k_work_cancel_delayable(&bt_done_work);
        }
        k_work_reschedule(&led_work, K_NO_WAIT); /* switch between breathing blue and white */
    }

    const struct zmk_ble_active_profile_changed *pev = as_zmk_ble_active_profile_changed(eh);
    if (pev != NULL) {
        bool connected = zmk_ble_active_profile_is_connected();
        /* Only a connection on the same profile counts, so switching to an
         * already-connected profile does not kick you out */
        if (zmk_keymap_layer_active(BT_LAYER) && pev->index == last_profile &&
            connected && !last_connected) {
            k_work_reschedule(&bt_done_work, K_MSEC(PAIR_DONE_DELAY_MS));
        }
        if (!connected && (last_connected || pev->index != last_profile)) {
            breathe_start = k_uptime_get(); /* breathing starts from dark */
        }
        last_profile = pev->index;
        last_connected = connected;
    }
    if (as_zmk_activity_state_changed(eh) != NULL) {
        k_work_reschedule(&led_work, K_NO_WAIT); /* fell asleep or woke up */
    }
    return ZMK_EV_EVENT_BUBBLE;
}
ZMK_LISTENER(togkey_led, state_listener);
ZMK_SUBSCRIPTION(togkey_led, zmk_layer_state_changed);
ZMK_SUBSCRIPTION(togkey_led, zmk_ble_active_profile_changed);
ZMK_SUBSCRIPTION(togkey_led, zmk_activity_state_changed);

// LED Backlight Toggle
static int on_pressed(struct zmk_behavior_binding *binding,
                      struct zmk_behavior_binding_event event) {
    if (last_tap != 0 && event.timestamp - last_tap <= DOUBLE_TAP_MS) {
        last_tap = 0;
        led_off = !led_off;
        settings_save_one("togkey/led_off", &led_off, sizeof(led_off));
        k_work_reschedule(&led_work, K_NO_WAIT);
    } else {
        last_tap = event.timestamp;
    }
    return ZMK_BEHAVIOR_OPAQUE;
}

static int on_released(struct zmk_behavior_binding *binding,
                       struct zmk_behavior_binding_event event) {
    return ZMK_BEHAVIOR_OPAQUE;
}

static const struct behavior_driver_api api = {
    .binding_pressed = on_pressed,
    .binding_released = on_released,
};

BEHAVIOR_DT_INST_DEFINE(0, NULL, NULL, NULL, NULL, POST_KERNEL,
                        CONFIG_KERNEL_INIT_PRIORITY_DEFAULT, &api);