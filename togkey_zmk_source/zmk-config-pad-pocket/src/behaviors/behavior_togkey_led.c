#define DT_DRV_COMPAT zmk_behavior_togkey_led

#include <zephyr/device.h>
#include <zephyr/kernel.h>
#include <zephyr/drivers/led_strip.h>
#include <zephyr/settings/settings.h>
#include <zephyr/logging/log.h>
#include <drivers/behavior.h>
#include <zmk/rgb_underglow.h>
#include <zmk/event_manager.h>
#include <zmk/events/layer_state_changed.h>
#include <zmk/events/battery_state_changed.h>
#include <zmk/events/ble_active_profile_changed.h>
#include <zmk/events/position_state_changed.h>
#include <zmk/keymap.h>
#include <zmk/battery.h>
#include <zmk/ble.h>

LOG_MODULE_DECLARE(zmk, CONFIG_ZMK_LOG_LEVEL);

// Tunable Variables
#define BT_LAYER             1
#define BT_LAYER_TIMEOUT_MS  (1 * 60 * 1000)
#define PAIR_DONE_DELAY_MS   1500   /* how long to show "paired!" before leaving the BT layer */
#define NUM_PIXELS           2
#define BREATHE_PERIOD_MS    1200   /* BT layer: waiting pulse speed */
#define BREATHE_MAX_PCT      90     /* BT layer: waiting pulse peak brightness */
#define TAP_BRIGHTNESS       90     /* brightness of a key's LED while it is pressed */
#define TAP_FADE_MS          300    /* fade-out time after release */
#define TOGGLE_CONFIRM_MS    400    /* both LEDs light briefly when the on/off toggle fires */
#define BOOT_DELAY_MS        500   /* wait for ZMK to load settings before taking over the strip */
#define BOOT_BLINK_MS        250    /* length of each on/off step of the two-blink power-on cue */
#define BOOT_FADE_MS         600    /* the second blink fades out over this long */

/* Key position -> which LED lights for it. Swap to {1, 0} if the lights land on the wrong keys. */
static const uint8_t pos_pixel[NUM_PIXELS] = {0, 1};

/* BT layer colors: blue, green, magenta, yellow */
static const uint16_t profile_hue[4] = {225, 120, 300, 55};

void togkey_led_flash(uint8_t blinks, uint16_t period_ms); /* defined further down */

enum batt_level { LVL_OK, LVL_LOW, LVL_CRIT };

static bool led_off;
static bool in_bt_layer;
static bool bt_active;            /* BT-layer display is running */
static bool ug_off;               /* ZMK underglow has been switched off (we draw the strip ourselves) */
static uint8_t last_profile;
static int64_t breathe_start;     /* breathing restarts from dark at this time */
static uint8_t tick_prof = 0xFF;  /* profile seen by the last tick (0xFF = re-baseline) */
static bool tick_connected;
static bool done_pending;         /* pairing finished, about to leave the BT layer */
static enum batt_level lvl = LVL_OK;

/* per-key light state: held = key is down (full brightness), fade_end = when the fade-out finishes */
static bool held[NUM_PIXELS];
static int64_t fade_end[NUM_PIXELS];
static uint16_t fade_len[NUM_PIXELS];   /* length of the fade that ends at fade_end */

/* flash (blink) state, used on the BT layer */
static bool flashing;
static bool flash_dark;
static uint8_t flash_steps;
static uint16_t flash_period_ms = 100;

#define STRIP_NODE DT_CHOSEN(zmk_underglow)
static const struct device *strip = DEVICE_DT_GET(STRIP_NODE);

/* ---- Persistent LED on/off flag ---- */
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

/* ---- Battery level with a little hysteresis ---- */
static void update_battery(uint8_t pct) {
    if (pct <= 10) {
        lvl = LVL_CRIT;
    } else if (pct <= 20) {
        lvl = (lvl == LVL_CRIT && pct < 13) ? LVL_CRIT : LVL_LOW;
    } else if (lvl != LVL_OK && pct < 23) {
        lvl = LVL_LOW;
    } else {
        lvl = LVL_OK;
    }
}

/* ---- Direct strip drive ---- */
/* integer HSV (h 0-359, s/v 0-100) to RGB */
static struct led_rgb hsv(uint16_t h, uint8_t s, uint8_t v) {
    /* names avoid single capital letters: ZMK's keys.h defines V, S, etc. as macros */
    uint32_t val = v * 255 / 100, sat = s * 255 / 100;
    uint32_t rem = (h % 60) * 255 / 60;
    uint32_t lo = val * (255 - sat) / 255;
    uint32_t dn = val * (255 - sat * rem / 255) / 255;
    uint32_t up = val * (255 - sat * (255 - rem) / 255) / 255;
    switch ((h / 60) % 6) {
    case 0:  return (struct led_rgb){.r = val, .g = up, .b = lo};
    case 1:  return (struct led_rgb){.r = dn, .g = val, .b = lo};
    case 2:  return (struct led_rgb){.r = lo, .g = val, .b = up};
    case 3:  return (struct led_rgb){.r = lo, .g = dn, .b = val};
    case 4:  return (struct led_rgb){.r = up, .g = lo, .b = val};
    default: return (struct led_rgb){.r = val, .g = lo, .b = dn};
    }
}

/* Color of a lit key at the given brightness: white normally, orange when the battery is low,
 * red when critical */
static struct led_rgb tap_color(uint8_t bright) {
    if (lvl == LVL_CRIT) {
        return hsv(0, 100, bright);
    }
    if (lvl == LVL_LOW) {
        return hsv(25, 100, bright);
    }
    return hsv(0, 0, bright);
}

/* Brightness of one key's LED right now: full while held, then a smooth fade after release */
static uint8_t key_brightness(int i, int64_t now) {
    if (held[i]) {
        return TAP_BRIGHTNESS;
    }
    if (fade_end[i] <= now) {
        return 0;
    }
    int64_t rem = fade_end[i] - now;
    if (rem >= fade_len[i]) {
        return TAP_BRIGHTNESS;
    }
    /* squared so the fade looks even to the eye */
    uint32_t r = (uint32_t)(rem * 1000 / fade_len[i]); /* 0..1000 */
    return (uint8_t)((TAP_BRIGHTNESS * (r * r / 1000)) / 1000);
}

static void clear_keys(void) {
    for (int i = 0; i < NUM_PIXELS; i++) {
        held[i] = false;
        fade_end[i] = 0;
    }
}

/* Pairing finished: go back to the default layer */
static void bt_done(struct k_work *work) {
    if (zmk_keymap_layer_active(BT_LAYER)) {
        zmk_keymap_layer_to(0);
    }
}
static K_WORK_DELAYABLE_DEFINE(bt_done_work, bt_done);

static void led_tick(struct k_work *work);
static K_WORK_DELAYABLE_DEFINE(tick_work, led_tick);

static void led_tick(struct k_work *work) {
    if (!device_is_ready(strip)) {
        return;
    }

    struct led_rgb px[NUM_PIXELS];

    if (in_bt_layer) {
        uint8_t prof = zmk_ble_active_profile_index() % 4;

        /* Detect a device finishing its connection on the same profile.
         * Switching profiles or entering the layer only re-baselines, so cycling
         * onto an already-connected profile does not kick you out. */
        bool connected = zmk_ble_active_profile_is_connected();
        if (prof != tick_prof) {
            tick_prof = prof;
        } else if (connected && !tick_connected && !done_pending) {
            done_pending = true;
            togkey_led_flash(2, 150); /* "paired!" confirmation */
            k_work_reschedule(&bt_done_work, K_MSEC(PAIR_DONE_DELAY_MS));
        }
        tick_connected = connected;

        if (flashing && flash_dark) {
            /* blink-off phase: both LEDs dark together */
            px[0] = (struct led_rgb){0};
            px[1] = (struct led_rgb){0};
        } else if (flashing) {
            /* blink-on phase: both LEDs show the profile color so the count reads cleanly */
            struct led_rgb c = hsv(profile_hue[prof], 100, 50);
            px[0] = c;
            px[1] = c;
        } else {
            /* 1.2 s breathing cycle, fading all the way from off up to the peak.
             * The triangle wave is squared so the fade looks smooth to the eye. */
            uint32_t phase = (uint32_t)((k_uptime_get() - breathe_start) % BREATHE_PERIOD_MS);
            uint32_t half = BREATHE_PERIOD_MS / 2;
            uint32_t tri = (phase < half ? phase : BREATHE_PERIOD_MS - phase) * 1000 / half;
            uint8_t breathe = (BREATHE_MAX_PCT * (tri * tri / 1000)) / 1000;

            /* both LEDs: profile color, solid when connected, breathing when waiting */
            uint8_t bright = connected ? 50 : breathe;
            px[0] = hsv(profile_hue[prof], 100, bright);
            px[1] = px[0];
        }

        led_strip_update_rgb(strip, px, NUM_PIXELS);
        k_work_reschedule(&tick_work, K_MSEC(33));
        return;
    }

    /* Default layer: dark at rest, each key's LED lights while that key is pressed
     * and fades out after release */
    int64_t now = k_uptime_get();
    bool any = false;
    for (int i = 0; i < NUM_PIXELS; i++) {
        uint8_t b = key_brightness(i, now);
        px[i] = b ? tap_color(b) : (struct led_rgb){0};
        if (held[i] || fade_end[i] > now) {
            any = true;
        }
    }
    led_strip_update_rgb(strip, px, NUM_PIXELS);
    if (any) {
        k_work_reschedule(&tick_work, K_MSEC(33));
    }
}

/* Decides which display is active and makes sure ZMK's own underglow stays out of the way */
static void show_state(void) {
    if (in_bt_layer) {
        if (!bt_active) {
            bt_active = true;
            breathe_start = k_uptime_get();
            tick_prof = 0xFF; /* first tick re-baselines */
            done_pending = false;
            clear_keys();
        }
    } else if (bt_active) {
        bt_active = false;
        clear_keys();
    }

    if (!ug_off) {
        zmk_rgb_underglow_off(); /* we draw the strip; ZMK's underglow must not paint it */
        ug_off = true;
    }
    k_work_reschedule(&tick_work, K_NO_WAIT);
}

/* ---- Two-blink power-on cue (always shown, even if the user turned the LEDs off) ---- */
static uint8_t boot_phase;
static void boot_step(struct k_work *work);
static K_WORK_DELAYABLE_DEFINE(boot_work, boot_step);

static void boot_step(struct k_work *work) {
    if (in_bt_layer || boot_phase >= 4) {
        return;
    }
    /* phases: 0 blink 1 on, 1 blink 1 fades, 2 blink 2 on, 3 blink 2 fades */
    bool fading = (boot_phase % 2) == 1;
    int64_t now = k_uptime_get();
    for (int i = 0; i < NUM_PIXELS; i++) {
        if (fading) {
            held[i] = false;
            fade_len[i] = BOOT_FADE_MS;
            fade_end[i] = now + BOOT_FADE_MS;
        } else {
            held[i] = true;
            fade_end[i] = 0;
        }
    }
    boot_phase++;
    k_work_reschedule(&tick_work, K_NO_WAIT);
    if (boot_phase < 4) {
        /* wait out the lit time, or the whole fade, before the next step */
        k_work_reschedule(&boot_work, K_MSEC(fading ? BOOT_FADE_MS : BOOT_BLINK_MS));
    }
}

/* ---- Flash / blink (BT layer) ---- */
static void flash_step(struct k_work *work);
static K_WORK_DELAYABLE_DEFINE(flash_work, flash_step);

static void flash_step(struct k_work *work) {
    if (flash_steps == 0) {
        flashing = false;
        flash_dark = false;
        breathe_start = k_uptime_get(); /* status pulse starts fresh after the blinks */
        show_state();
        return;
    }
    flash_dark = !flash_dark;
    flash_steps--;
    k_work_reschedule(&flash_work, K_MSEC(flash_period_ms));
}

/* Called by the flash behavior and the profile-change handler */
void togkey_led_flash(uint8_t blinks, uint16_t period_ms) {
    flashing = true;
    flash_dark = false;
    flash_steps = blinks * 2;
    flash_period_ms = period_ms;
    k_work_reschedule(&flash_work, K_NO_WAIT);
}

/* ---- Boot: force known-good state after ZMK has loaded settings ---- */
static void apply_state(struct k_work *work) {
    update_battery(zmk_battery_state_of_charge());
    in_bt_layer = zmk_keymap_layer_active(BT_LAYER);
    last_profile = zmk_ble_active_profile_index();
    show_state();

    boot_phase = 0;
    k_work_schedule(&boot_work, K_NO_WAIT); /* two blinks: "I'm on" */
}
static K_WORK_DELAYABLE_DEFINE(apply_work, apply_state);

static int togkey_led_init(void) {
    k_work_schedule(&apply_work, K_MSEC(BOOT_DELAY_MS));
    return 0;
}
SYS_INIT(togkey_led_init, APPLICATION, CONFIG_APPLICATION_INIT_PRIORITY);

/* ---- Auto-exit so nobody can stay in the BT layer forever ---- */
static void bt_timeout(struct k_work *work) {
    if (zmk_keymap_layer_active(BT_LAYER)) {
        zmk_keymap_layer_to(0);
    }
}
static K_WORK_DELAYABLE_DEFINE(bt_timeout_work, bt_timeout);

/* ---- Events: layer, BLE profile, battery, key presses ---- */
static int state_listener(const zmk_event_t *eh) {
    const struct zmk_position_state_changed *kev = as_zmk_position_state_changed(eh);
    if (kev != NULL) {
        if (in_bt_layer || kev->position >= NUM_PIXELS) {
            return ZMK_EV_EVENT_BUBBLE;
        }
        uint8_t i = pos_pixel[kev->position];
        if (kev->state) {
            /* pressed: light that key's LED (not if the user turned LEDs off, except critical battery) */
            if (!led_off || lvl == LVL_CRIT) {
                held[i] = true;
                fade_end[i] = 0;
            }
        } else if (held[i]) {
            held[i] = false;
            fade_len[i] = TAP_FADE_MS;
            fade_end[i] = k_uptime_get() + TAP_FADE_MS;
        }
        k_work_reschedule(&tick_work, K_NO_WAIT);
        return ZMK_EV_EVENT_BUBBLE;
    }

    const struct zmk_layer_state_changed *lev = as_zmk_layer_state_changed(eh);
    if (lev != NULL) {
        if (lev->layer != BT_LAYER) {
            return ZMK_EV_EVENT_BUBBLE;
        }
        in_bt_layer = lev->state;
        if (in_bt_layer) {
            last_profile = zmk_ble_active_profile_index();
            k_work_reschedule(&bt_timeout_work, K_MSEC(BT_LAYER_TIMEOUT_MS));
        } else {
            k_work_cancel_delayable(&bt_timeout_work);
            k_work_cancel_delayable(&bt_done_work);
            done_pending = false;
        }
        show_state();
        return ZMK_EV_EVENT_BUBBLE;
    }

    const struct zmk_ble_active_profile_changed *pev = as_zmk_ble_active_profile_changed(eh);
    if (pev != NULL) {
        if (in_bt_layer && pev->index != last_profile) {
            togkey_led_flash(pev->index + 1, 200); /* N blinks for profile N */
        }
        last_profile = pev->index;
        return ZMK_EV_EVENT_BUBBLE;
    }

    const struct zmk_battery_state_changed *bev = as_zmk_battery_state_changed(eh);
    if (bev != NULL) {
        update_battery(bev->state_of_charge);
    }
    return ZMK_EV_EVENT_BUBBLE;
}
ZMK_LISTENER(togkey_led, state_listener);
ZMK_SUBSCRIPTION(togkey_led, zmk_position_state_changed);
ZMK_SUBSCRIPTION(togkey_led, zmk_layer_state_changed);
ZMK_SUBSCRIPTION(togkey_led, zmk_ble_active_profile_changed);
ZMK_SUBSCRIPTION(togkey_led, zmk_battery_state_changed);

/* ---- On/off toggle (also called from the keymap via &togkey_led) ---- */
void togkey_led_toggle(void) {
    led_off = !led_off;
    settings_save_one("togkey/led_off", &led_off, sizeof(led_off)); /* immediate, no debounce */

    if (!in_bt_layer) {
        /* brief confirmation so the user sees the gesture registered */
        int64_t until = k_uptime_get() + TOGGLE_CONFIRM_MS;
        for (int i = 0; i < NUM_PIXELS; i++) {
            held[i] = false;
            fade_len[i] = TAP_FADE_MS;
            fade_end[i] = until;
        }
        k_work_reschedule(&tick_work, K_NO_WAIT);
    }
}

static int on_pressed(struct zmk_behavior_binding *binding,
                      struct zmk_behavior_binding_event event) {
    togkey_led_toggle();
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