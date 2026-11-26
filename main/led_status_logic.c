#include "led_status_logic.h"

#include <stddef.h>

/*
 * High-separation palette calibrated for bare WS2812B-0807 (no diffuser, bright green die):
 *   - WIFI USB/IP : Vivid Purple (R+B, G=0)
 *   - WIFI HID    : Pure Green   (G only, R=0 B=0)
 *   - BLE HID     : Pure Blue    (B only, R=0 G=0)
 *   - SoftAP Prov : Warm Orange  (R + low G ~5:1, B=0)
 *   - Boot Error  : Pure Red     (R only, G=0 B=0)
 */
static const led_rgb_t COLOR_OFF        = {   0,   0,   0 };
static const led_rgb_t COLOR_PURPLE     = { 230,   0, 255 }; /* WIFI USB/IP */
static const led_rgb_t COLOR_GREEN      = {   0, 220,   0 }; /* WIFI HID */
static const led_rgb_t COLOR_BLUE       = {   0,   0, 255 }; /* BLE HID */
static const led_rgb_t COLOR_ORANGE     = { 255,  50,   0 }; /* SoftAP Provisioning */
static const led_rgb_t COLOR_RED        = { 255,   0,   0 }; /* Error / No Profiles / Rejected */
static const led_rgb_t COLOR_WHITE      = { 255, 200, 230 }; /* Neutral white (G attenuated) */
static const led_rgb_t COLOR_DETACH     = { 255,  20,   0 }; /* USB Detach */
static const led_rgb_t COLOR_CYAN_CLEAR = {   0, 200, 255 }; /* BLE Clear Bonds */

static int64_t positive_mod(int64_t val, int64_t mod)
{
    int64_t r = val % mod;
    return (r < 0) ? (r + mod) : r;
}

static uint8_t scale_channel(uint8_t ch, uint8_t level_255, uint8_t max_brightness)
{
    if (ch == 0 || level_255 == 0 || max_brightness == 0) {
        return 0;
    }
    uint32_t v = ((uint32_t)ch * (uint32_t)level_255 + 127U) / 255U;
    v = (v * (uint32_t)max_brightness + 127U) / 255U;
    /* Preserve visibility for faint non-zero channels during low-brightness breathing */
    if (v == 0 && ch >= 32 && level_255 >= 32 && max_brightness >= 10) {
        v = 1;
    }
    return (v > 255U) ? 255U : (uint8_t)v;
}

static led_rgb_t scale_rgb(led_rgb_t c, uint8_t level_255, uint8_t max_brightness)
{
    led_rgb_t out = {
        .r = scale_channel(c.r, level_255, max_brightness),
        .g = scale_channel(c.g, level_255, max_brightness),
        .b = scale_channel(c.b, level_255, max_brightness),
    };
    return out;
}

/* Smooth quadratic breathing curve in [16..255] over period_ms */
static uint8_t breath_level(int64_t now_ms, int64_t period_ms)
{
    const int64_t half = period_ms / 2;
    const int64_t pos = positive_mod(now_ms, period_ms);
    const int64_t tri = (pos < half) ? pos : (period_ms - pos); /* 0..half */
    /* Quadratic ease-in-out approximation: (tri^2 / half^2) mapped to 16..255 */
    const uint32_t norm = (uint32_t)((tri * 1000LL) / half);    /* 0..1000 */
    const uint32_t quad = (norm * norm) / 1000U;                /* 0..1000 */
    return (uint8_t)(16U + ((239U * quad + 500U) / 1000U));
}

static bool square_blink_on(int64_t now_ms, int64_t period_ms, int64_t on_ms)
{
    return positive_mod(now_ms, period_ms) < on_ms;
}

static bool double_heartbeat_on(int64_t now_ms)
{
    /* 1500ms period: ON [0..120), OFF [120..240), ON [240..360), OFF [360..1500) */
    const int64_t p = positive_mod(now_ms, 1500LL);
    return (p < 120LL) || (p >= 240LL && p < 360LL);
}

static bool single_heartbeat_on(int64_t now_ms)
{
    /* 2000ms period: brief ON [0..160), OFF [160..2000) */
    return positive_mod(now_ms, 2000LL) < 160LL;
}

static bool boot_error_sos_on(int64_t now_ms)
{
    /*
     * ITU Morse SOS (... --- ...) with unit = 120ms (total cycle = 34 * 120 = 4080ms):
     *   S: u = 0, 2, 4            (3 dots, 120ms each, 120ms intra-char gap)
     *   gap: u = 5..7             (360ms inter-char gap)
     *   O: u = 8..10, 12..14, 16..18 (3 dashes, 360ms each, 120ms intra-char gap)
     *   gap: u = 19..21           (360ms inter-char gap)
     *   S: u = 22, 24, 26         (3 dots, 120ms each)
     *   pause: u = 27..33         (840ms word pause)
     */
    const int64_t u = positive_mod(now_ms, 4080LL) / 120LL;
    return (u == 0LL || u == 2LL || u == 4LL) ||
           (u >= 8LL && u <= 10LL) ||
           (u >= 12LL && u <= 14LL) ||
           (u >= 16LL && u <= 18LL) ||
           (u == 22LL || u == 24LL || u == 26LL);
}

static led_rgb_t eval_live_with_activity(led_rgb_t base,
                                         const led_feedback_state_t *fb,
                                         int64_t now_ms,
                                         uint8_t max_brightness)
{
    const bool active_tx = (fb != NULL) &&
                           (fb->last_tx_activity_ms > 0) &&
                           (now_ms >= fb->last_tx_activity_ms) &&
                           ((now_ms - fb->last_tx_activity_ms) < LED_TX_ACTIVITY_WINDOW_MS);
    if (active_tx && (((now_ms / 62LL) & 1LL) == 0LL)) {
        /* Distinct ~8Hz NIC activity brighten (blend 35% toward white at 100% level) */
        led_rgb_t hi = {
            .r = (uint8_t)(((uint32_t)base.r * 13U + 255U * 7U) / 20U),
            .g = (uint8_t)(((uint32_t)base.g * 13U + 200U * 7U) / 20U),
            .b = (uint8_t)(((uint32_t)base.b * 13U + 230U * 7U) / 20U),
        };
        return scale_rgb(hi, 255, max_brightness);
    }
    /* Calm 55% steady glow when live and idle so TX shimmer stands out clearly */
    return scale_rgb(base, 140, max_brightness);
}

led_rgb_t led_status_mode_color(app_mode_t mode)
{
    switch (mode) {
    case APP_MODE_WIFI_USBIP: return COLOR_PURPLE;
    case APP_MODE_WIFI_HID:   return COLOR_GREEN;
    case APP_MODE_BLE_HID:    return COLOR_BLUE;
    default:                  return COLOR_RED;
    }
}

led_rgb_t led_status_eval(const app_status_t *st,
                          const led_feedback_state_t *fb,
                          int64_t now_ms,
                          uint8_t max_brightness)
{
    if (max_brightness == 0) {
        return COLOR_OFF;
    }

    /* Priority 1: Fatal boot error -> Red Morse SOS (... --- ..., 4080ms cycle) */
    if (fb != NULL && fb->boot_error) {
        return boot_error_sos_on(now_ms) ? scale_rgb(COLOR_RED, 255, max_brightness) : COLOR_OFF;
    }

    /* Priority 2: Cross-radio mode switching right before esp_restart */
    if (fb != NULL && fb->switching_active) {
        return scale_rgb(led_status_mode_color(fb->switching_target), 255, max_brightness);
    }

    /* Priority 3: Button long-press or hot mode-switch confirmation flashes */
    if (fb != NULL &&
        fb->confirm_kind != LED_CONFIRM_NONE &&
        now_ms >= fb->confirm_start_ms &&
        now_ms < fb->confirm_until_ms) {
        const int64_t elapsed = now_ms - fb->confirm_start_ms;
        const bool on = (elapsed % 160LL) < 80LL;
        led_rgb_t col = COLOR_WHITE;
        if (fb->confirm_kind == LED_CONFIRM_MODE_HOT) {
            col = led_status_mode_color(fb->confirm_mode);
        } else if (fb->confirm_kind == LED_CONFIRM_PROV_TOGGLE) {
            col = COLOR_ORANGE;
        } else if (fb->confirm_kind == LED_CONFIRM_BLE_CLEAR) {
            col = COLOR_CYAN_CLEAR;
        } else if (fb->confirm_kind == LED_CONFIRM_REJECTED) {
            col = COLOR_RED;
        }
        return on ? scale_rgb(col, 255, max_brightness) : COLOR_OFF;
    }

    /* Priority 4: BOOT button held past 1.2s, approaching 3.0s long press */
    if (fb != NULL && fb->btn_hold_pending) {
        return square_blink_on(now_ms, 240LL, 120LL)
                   ? scale_rgb(COLOR_WHITE, 255, max_brightness)
                   : COLOR_OFF;
    }

    /* Priority 5: USB attach / detach transient flash */
    if (fb != NULL &&
        fb->usb_flash_kind != LED_USB_FLASH_NONE &&
        now_ms >= fb->usb_flash_start_ms &&
        now_ms < fb->usb_flash_until_ms) {
        const int64_t elapsed = now_ms - fb->usb_flash_start_ms;
        if (fb->usb_flash_kind == LED_USB_FLASH_ATTACH) {
            /* 2 crisp white flashes: [0..90), [180..270) */
            const bool on = (elapsed < 90LL) || (elapsed >= 180LL && elapsed < 270LL);
            return on ? scale_rgb(COLOR_WHITE, 255, max_brightness) : COLOR_OFF;
        }
        /* LED_USB_FLASH_DETACH: 1 solid orange-red flash */
        return scale_rgb(COLOR_DETACH, 255, max_brightness);
    }

    if (st == NULL) {
        return COLOR_OFF;
    }

    /* Priority 6: Steady-State Pattern (Plan A) */
    if (app_mode_is_wifi(st->mode) && st->wifi_state == NET_STATE_PROVISIONING) {
        if (st->prov_testing) {
            return square_blink_on(now_ms, 300LL, 150LL)
                       ? scale_rgb(COLOR_ORANGE, 255, max_brightness)
                       : COLOR_OFF;
        }
        if (st->prov_ap_clients > 0 || st->prov_last_ok) {
            return scale_rgb(COLOR_ORANGE, 255, max_brightness);
        }
        return scale_rgb(COLOR_ORANGE, breath_level(now_ms, 2000LL), max_brightness);
    }

    const led_rgb_t mode_col = led_status_mode_color(st->mode);

    if (app_mode_is_wifi(st->mode)) {
        if (st->wifi_state == NET_STATE_NO_PROFILES) {
            return square_blink_on(now_ms, 1000LL, 500LL)
                       ? scale_rgb(COLOR_RED, 255, max_brightness)
                       : COLOR_OFF;
        }
        if (st->wifi_state != NET_STATE_CONNECTED) {
            /* SCANNING / CONNECTING / OFF */
            return square_blink_on(now_ms, 300LL, 150LL)
                       ? scale_rgb(mode_col, 255, max_brightness)
                       : COLOR_OFF;
        }
        if (st->bridge_client_connected) {
            if (st->usb_attached) {
                return eval_live_with_activity(mode_col, fb, now_ms, max_brightness);
            }
            return double_heartbeat_on(now_ms)
                       ? scale_rgb(mode_col, 255, max_brightness)
                       : COLOR_OFF;
        }
        /* Wi-Fi connected, waiting for host bridge client */
        if (st->usb_attached) {
            return scale_rgb(mode_col, breath_level(now_ms, 2000LL), max_brightness);
        }
        return single_heartbeat_on(now_ms)
                   ? scale_rgb(mode_col, 230, max_brightness)
                   : COLOR_OFF;
    }

    /* BLE HID Mode */
    if (st->ble_state == BLE_STATE_SUBSCRIBED) {
        if (st->usb_attached) {
            return eval_live_with_activity(mode_col, fb, now_ms, max_brightness);
        }
        return double_heartbeat_on(now_ms)
                   ? scale_rgb(mode_col, 255, max_brightness)
                   : COLOR_OFF;
    }
    if (st->ble_state == BLE_STATE_CONNECTED) {
        return square_blink_on(now_ms, 400LL, 200LL)
                   ? scale_rgb(mode_col, 255, max_brightness)
                   : COLOR_OFF;
    }
    /* BLE_STATE_ADVERTISING / BLE_STATE_OFF */
    if (st->usb_attached) {
        return scale_rgb(mode_col, breath_level(now_ms, 2000LL), max_brightness);
    }
    return single_heartbeat_on(now_ms)
               ? scale_rgb(mode_col, 230, max_brightness)
               : COLOR_OFF;
}
