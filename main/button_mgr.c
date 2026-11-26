#include "button_mgr.h"
#include "board.h"

#include <stdbool.h>
#include <stdint.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "driver/gpio.h"
#include "esp_check.h"
#include "esp_log.h"
#include "esp_timer.h"

static const char *TAG = "button_mgr";

#define BTN_POLL_MS         20
#define BTN_DEBOUNCE_MS     50
#define BTN_SHORT_MAX_MS    1200
#define BTN_LONG_MS         3000

static button_event_cb_t s_cb = NULL;
static void *s_cb_ctx = NULL;

static void button_task(void *arg)
{
    (void)arg;

    /* Wait until BOOT button is released after power-on before monitoring. */
    while (gpio_get_level(BOARD_PIN_BOOT_BTN) == 0) {
        vTaskDelay(pdMS_TO_TICKS(BTN_POLL_MS));
    }

    bool pressed = false;
    bool hold_pending_fired = false;
    bool long_fired = false;
    int64_t press_start_ms = 0;

    while (true) {
        const bool raw_low = (gpio_get_level(BOARD_PIN_BOOT_BTN) == 0);
        const int64_t now_ms = esp_timer_get_time() / 1000LL;

        if (raw_low && !pressed) {
            pressed = true;
            hold_pending_fired = false;
            long_fired = false;
            press_start_ms = now_ms;
        } else if (raw_low && pressed) {
            const int64_t held_ms = now_ms - press_start_ms;
            if (!hold_pending_fired && !long_fired && held_ms > BTN_SHORT_MAX_MS) {
                hold_pending_fired = true;
                if (s_cb != NULL) {
                    s_cb(BUTTON_EVENT_HOLD_PENDING, s_cb_ctx);
                }
            }
            if (!long_fired && held_ms >= BTN_LONG_MS) {
                long_fired = true;
                hold_pending_fired = false;
                ESP_LOGI(TAG, "BOOT button long press (%lld ms)", (long long)held_ms);
                if (s_cb != NULL) {
                    s_cb(BUTTON_EVENT_LONG_PRESS, s_cb_ctx);
                }
            }
        } else if (!raw_low && pressed) {
            const int64_t held_ms = now_ms - press_start_ms;
            pressed = false;
            if (!long_fired && held_ms >= BTN_DEBOUNCE_MS && held_ms <= BTN_SHORT_MAX_MS) {
                ESP_LOGI(TAG, "BOOT button short press (%lld ms)", (long long)held_ms);
                if (s_cb != NULL) {
                    s_cb(BUTTON_EVENT_SHORT_PRESS, s_cb_ctx);
                }
            } else if (!long_fired && hold_pending_fired) {
                if (s_cb != NULL) {
                    s_cb(BUTTON_EVENT_HOLD_CANCELED, s_cb_ctx);
                }
            }
            hold_pending_fired = false;
            long_fired = false;
        }

        vTaskDelay(pdMS_TO_TICKS(BTN_POLL_MS));
    }
}

esp_err_t button_mgr_init(button_event_cb_t cb, void *ctx)
{
    s_cb = cb;
    s_cb_ctx = ctx;

    const gpio_config_t io_cfg = {
        .pin_bit_mask = (1ULL << BOARD_PIN_BOOT_BTN),
        .mode = GPIO_MODE_INPUT,
        .pull_up_en = GPIO_PULLUP_ENABLE,
        .pull_down_en = GPIO_PULLDOWN_DISABLE,
        .intr_type = GPIO_INTR_DISABLE,
    };
    ESP_RETURN_ON_ERROR(gpio_config(&io_cfg), TAG, "gpio_config failed");

    BaseType_t ok = xTaskCreate(button_task, "button_mgr", 3072, NULL, 5, NULL);
    ESP_RETURN_ON_FALSE(ok == pdPASS, ESP_ERR_NO_MEM, TAG, "create button task failed");
    return ESP_OK;
}
