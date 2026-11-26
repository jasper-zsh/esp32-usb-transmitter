#include "ui_screen.h"
#include "board.h"
#include "led_status_logic.h"

#include <stdbool.h>
#include <stdint.h>
#include <string.h>
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "esp_check.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "led_strip.h"

static const char *TAG = "ui_led";

static SemaphoreHandle_t s_status_mutex = NULL;
static SemaphoreHandle_t s_led_mutex = NULL;
static app_status_t s_status;
static led_feedback_state_t s_fb;
static led_strip_handle_t s_strip = NULL;
static led_rgb_t s_last_rgb = { 0, 0, 0 };
static bool s_has_last_rgb = false;

static void push_led_rgb(led_rgb_t rgb, bool force)
{
    if (s_strip == NULL || s_led_mutex == NULL) {
        return;
    }
    xSemaphoreTake(s_led_mutex, portMAX_DELAY);
    if (!force && s_has_last_rgb &&
        rgb.r == s_last_rgb.r && rgb.g == s_last_rgb.g && rgb.b == s_last_rgb.b) {
        xSemaphoreGive(s_led_mutex);
        return;
    }
    esp_err_t err = led_strip_set_pixel(s_strip, 0, rgb.r, rgb.g, rgb.b);
    if (err == ESP_OK) {
        err = led_strip_refresh(s_strip);
    }
    if (err == ESP_OK) {
        s_last_rgb = rgb;
        s_has_last_rgb = true;
    } else {
        ESP_LOGW(TAG, "led_strip refresh failed: %s", esp_err_to_name(err));
    }
    xSemaphoreGive(s_led_mutex);
}

static void ui_led_task(void *arg)
{
    (void)arg;
    int64_t last_rate_ms = esp_timer_get_time() / 1000LL;
    uint32_t last_rate_pkts = 0;

    while (true) {
        const int64_t now_ms = esp_timer_get_time() / 1000LL;

        app_status_t snap;
        led_feedback_state_t fb;

        xSemaphoreTake(s_status_mutex, portMAX_DELAY);

        /* Compute smoothed live packet rate (Hz) every 500 ms (shared by /api/status & CLI) */
        const int64_t rate_dt = now_ms - last_rate_ms;
        if (rate_dt >= 500) {
            uint32_t delta = (s_status.tx_packets >= last_rate_pkts)
                                 ? (s_status.tx_packets - last_rate_pkts)
                                 : 0;
            uint32_t hz = (delta * 1000UL + (uint32_t)(rate_dt / 2)) / (uint32_t)rate_dt;
            if (hz > 999UL) {
                hz = 999UL;
            }
            s_status.hid_rate_hz = (uint16_t)hz;
            last_rate_pkts = s_status.tx_packets;
            last_rate_ms = now_ms;
        }

        if (s_status.toast[0] != '\0' && now_ms >= s_status.toast_until_ms) {
            s_status.toast[0] = '\0';
        }

        snap = s_status;
        fb = s_fb;
        xSemaphoreGive(s_status_mutex);

        const led_rgb_t rgb = led_status_eval(&snap, &fb, now_ms,
                                              (uint8_t)CONFIG_USBTX_ZERO_LED_MAX_BRIGHTNESS);
        push_led_rgb(rgb, false);

        vTaskDelay(pdMS_TO_TICKS(30));
    }
}

esp_err_t ui_screen_init(app_mode_t initial_mode)
{
    s_status_mutex = xSemaphoreCreateMutex();
    ESP_RETURN_ON_FALSE(s_status_mutex != NULL, ESP_ERR_NO_MEM, TAG, "mutex alloc failed");
    s_led_mutex = xSemaphoreCreateMutex();
    ESP_RETURN_ON_FALSE(s_led_mutex != NULL, ESP_ERR_NO_MEM, TAG, "led mutex alloc failed");

    memset(&s_status, 0, sizeof(s_status));
    memset(&s_fb, 0, sizeof(s_fb));
    s_status.mode = initial_mode;

    led_strip_config_t strip_cfg = {
        .strip_gpio_num = BOARD_PIN_RGB_LED,
        .max_leds = 1,
        .led_model = LED_MODEL_WS2812,
#if defined(CONFIG_USBTX_ZERO_LED_ORDER_GRB)
        .color_component_format = LED_STRIP_COLOR_COMPONENT_FMT_GRB,
#else
        .color_component_format = LED_STRIP_COLOR_COMPONENT_FMT_RGB,
#endif
        .flags = {
            .invert_out = false,
        },
    };
    led_strip_rmt_config_t rmt_cfg = {
        .clk_src = RMT_CLK_SRC_DEFAULT,
        .resolution_hz = 10 * 1000 * 1000, /* 10 MHz */
        .mem_block_symbols = 0,            /* Use ESP32-S3 default (48 symbols = 1 RMT block) */
        .flags = {
            .with_dma = false,
        },
    };
    ESP_RETURN_ON_ERROR(led_strip_new_rmt_device(&strip_cfg, &rmt_cfg, &s_strip),
                        TAG, "led_strip_new_rmt_device failed");
    (void)led_strip_clear(s_strip);

    const int64_t now_ms = esp_timer_get_time() / 1000LL;
    const led_rgb_t init_rgb = led_status_eval(&s_status, &s_fb, now_ms,
                                               (uint8_t)CONFIG_USBTX_ZERO_LED_MAX_BRIGHTNESS);
    push_led_rgb(init_rgb, true);

    BaseType_t ok = xTaskCreate(ui_led_task, "ui_led", 3072, NULL, 3, NULL);
    ESP_RETURN_ON_FALSE(ok == pdPASS, ESP_ERR_NO_MEM, TAG, "create ui_led task failed");

    ESP_LOGI(TAG, "WS2812B status LED ready on GPIO%d (order=%s, max_brightness=%d)",
             (int)BOARD_PIN_RGB_LED,
#if defined(CONFIG_USBTX_ZERO_LED_ORDER_GRB)
             "GRB",
#else
             "RGB",
#endif
             CONFIG_USBTX_ZERO_LED_MAX_BRIGHTNESS);
    return ESP_OK;
}

void ui_screen_get_status(app_status_t *out_status)
{
    if (out_status == NULL || s_status_mutex == NULL) {
        return;
    }
    xSemaphoreTake(s_status_mutex, portMAX_DELAY);
    *out_status = s_status;
    xSemaphoreGive(s_status_mutex);
}

void ui_screen_update(ui_status_mutator_t mutator, void *ctx)
{
    if (mutator == NULL || s_status_mutex == NULL) {
        return;
    }
    xSemaphoreTake(s_status_mutex, portMAX_DELAY);
    const uint32_t prev_tx = s_status.tx_packets;
    const uint32_t prev_rx = s_status.rx_packets;
    const uint32_t prev_fwd = s_status.fwd_packets;

    mutator(&s_status, ctx);

    if (s_status.tx_packets != prev_tx ||
        s_status.rx_packets != prev_rx ||
        s_status.fwd_packets != prev_fwd) {
        s_fb.last_tx_activity_ms = esp_timer_get_time() / 1000LL;
    }
    xSemaphoreGive(s_status_mutex);
}

static void set_toast_mutator(app_status_t *st, void *ctx)
{
    typedef struct {
        const char *msg;
        int64_t until_ms;
    } toast_ctx_t;
    const toast_ctx_t *tc = (const toast_ctx_t *)ctx;
    strlcpy(st->toast, tc->msg, sizeof(st->toast));
    st->toast_until_ms = tc->until_ms;
}

void ui_screen_toast(const char *msg, uint32_t duration_ms)
{
    if (msg == NULL) {
        return;
    }
    struct {
        const char *msg;
        int64_t until_ms;
    } tc = {
        .msg = msg,
        .until_ms = (esp_timer_get_time() / 1000LL) + (int64_t)duration_ms,
    };
    ui_screen_update(set_toast_mutator, &tc);
}

void ui_screen_notify_button_hold(bool pending)
{
    if (s_status_mutex == NULL) {
        return;
    }
    xSemaphoreTake(s_status_mutex, portMAX_DELAY);
    s_fb.btn_hold_pending = pending;
    xSemaphoreGive(s_status_mutex);
}

void ui_screen_notify_event(ui_feedback_event_t ev)
{
    if (s_status_mutex == NULL) {
        return;
    }
    const int64_t now_ms = esp_timer_get_time() / 1000LL;
    xSemaphoreTake(s_status_mutex, portMAX_DELAY);
    switch (ev) {
    case UI_FEEDBACK_USB_ATTACH:
        s_fb.usb_flash_kind = LED_USB_FLASH_ATTACH;
        s_fb.usb_flash_start_ms = now_ms;
        s_fb.usb_flash_until_ms = now_ms + LED_USB_ATTACH_FLASH_MS;
        break;
    case UI_FEEDBACK_USB_DETACH:
        s_fb.usb_flash_kind = LED_USB_FLASH_DETACH;
        s_fb.usb_flash_start_ms = now_ms;
        s_fb.usb_flash_until_ms = now_ms + LED_USB_DETACH_FLASH_MS;
        break;
    case UI_FEEDBACK_MODE_HOT_SWITCH:
        s_fb.confirm_kind = LED_CONFIRM_MODE_HOT;
        s_fb.confirm_mode = s_status.mode;
        s_fb.confirm_start_ms = now_ms;
        s_fb.confirm_until_ms = now_ms + LED_CONFIRM_HOT_SWITCH_MS;
        break;
    case UI_FEEDBACK_PROV_TOGGLE:
        s_fb.btn_hold_pending = false;
        s_fb.confirm_kind = LED_CONFIRM_PROV_TOGGLE;
        s_fb.confirm_start_ms = now_ms;
        s_fb.confirm_until_ms = now_ms + LED_CONFIRM_LONG_PRESS_MS;
        break;
    case UI_FEEDBACK_BLE_CLEAR_BONDS:
        s_fb.btn_hold_pending = false;
        s_fb.confirm_kind = LED_CONFIRM_BLE_CLEAR;
        s_fb.confirm_start_ms = now_ms;
        s_fb.confirm_until_ms = now_ms + LED_CONFIRM_LONG_PRESS_MS;
        break;
    case UI_FEEDBACK_ACTION_REJECTED:
        s_fb.btn_hold_pending = false;
        s_fb.confirm_kind = LED_CONFIRM_REJECTED;
        s_fb.confirm_start_ms = now_ms;
        s_fb.confirm_until_ms = now_ms + LED_CONFIRM_REJECT_MS;
        break;
    default:
        break;
    }
    xSemaphoreGive(s_status_mutex);
}

void ui_screen_show_switching(app_mode_t target_mode)
{
    if (s_status_mutex == NULL) {
        return;
    }
    const int64_t now_ms = esp_timer_get_time() / 1000LL;
    xSemaphoreTake(s_status_mutex, portMAX_DELAY);
    s_fb.btn_hold_pending = false;
    s_fb.switching_active = true;
    s_fb.switching_target = target_mode;
    app_status_t snap = s_status;
    led_feedback_state_t fb = s_fb;
    xSemaphoreGive(s_status_mutex);

    const led_rgb_t rgb = led_status_eval(&snap, &fb, now_ms,
                                          (uint8_t)CONFIG_USBTX_ZERO_LED_MAX_BRIGHTNESS);
    push_led_rgb(rgb, true);
}

void ui_screen_show_boot_error(const char *step, esp_err_t err, size_t free_int_bytes)
{
    ESP_LOGE(TAG, "BOOT ERROR step=%s err=%s (0x%X) free_int=%uKB",
             step ? step : "unknown", esp_err_to_name(err), (unsigned)err,
             (unsigned)(free_int_bytes / 1024U));
    if (s_status_mutex == NULL) {
        return;
    }
    xSemaphoreTake(s_status_mutex, portMAX_DELAY);
    s_fb.boot_error = true;
    s_fb.btn_hold_pending = false;
    xSemaphoreGive(s_status_mutex);
    /* Keep ui_led_task alive so red Morse SOS continues while halted */
}
