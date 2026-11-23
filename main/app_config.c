#include "app_config.h"

#include <string.h>
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "esp_check.h"
#include "esp_log.h"
#include "nvs.h"
#include "nvs_flash.h"

#if defined(__has_include)
#if __has_include("wifi_secrets.h")
#include "wifi_secrets.h"
#endif
#endif

static const char *TAG = "app_config";

#define NVS_NAMESPACE       "usbtx_cfg"
#define NVS_KEY_MODE        "mode"
#define NVS_KEY_WIFI_BLOB   "wifi_list"
#define NVS_KEY_SEEDED      "seeded_v1"

typedef struct __attribute__((packed)) {
    uint8_t version;
    uint8_t count;
    wifi_profile_t profiles[APP_MAX_WIFI_PROFILES];
} nvs_wifi_blob_t;

#define WIFI_BLOB_VERSION   1

static SemaphoreHandle_t s_cfg_mutex = NULL;
static app_config_t s_cfg;

static void sort_profiles_locked(void)
{
    /* Insertion sort by ascending priority (1 = highest), preserving relative order on ties */
    for (int i = 1; i < s_cfg.wifi_count; i++) {
        wifi_profile_t key = s_cfg.wifi_profiles[i];
        int j = i - 1;
        while (j >= 0 && s_cfg.wifi_profiles[j].priority > key.priority) {
            s_cfg.wifi_profiles[j + 1] = s_cfg.wifi_profiles[j];
            j--;
        }
        s_cfg.wifi_profiles[j + 1] = key;
    }
}

static esp_err_t save_wifi_blob_locked(void)
{
    nvs_handle_t h = 0;
    ESP_RETURN_ON_ERROR(nvs_open(NVS_NAMESPACE, NVS_READWRITE, &h), TAG, "nvs_open failed");

    nvs_wifi_blob_t blob;
    memset(&blob, 0, sizeof(blob));
    blob.version = WIFI_BLOB_VERSION;
    blob.count = s_cfg.wifi_count;
    memcpy(blob.profiles, s_cfg.wifi_profiles, sizeof(blob.profiles));

    esp_err_t err = nvs_set_blob(h, NVS_KEY_WIFI_BLOB, &blob, sizeof(blob));
    if (err == ESP_OK) {
        err = nvs_set_u8(h, NVS_KEY_SEEDED, 1);
    }
    if (err == ESP_OK) {
        err = nvs_commit(h);
    }
    nvs_close(h);
    return err;
}

static void apply_compile_time_seed_locked(void)
{
#ifdef WIFI_SEED_PROFILES
    const wifi_profile_t seeds[] = { WIFI_SEED_PROFILES };
    const size_t n = sizeof(seeds) / sizeof(seeds[0]);
    s_cfg.wifi_count = 0;
    for (size_t i = 0; i < n && s_cfg.wifi_count < APP_MAX_WIFI_PROFILES; i++) {
        if (seeds[i].ssid[0] == '\0') {
            continue;
        }
        wifi_profile_t *dst = &s_cfg.wifi_profiles[s_cfg.wifi_count++];
        memset(dst, 0, sizeof(*dst));
        dst->priority = (seeds[i].priority == 0) ? 50 : seeds[i].priority;
        dst->enabled = seeds[i].enabled;
        strlcpy(dst->ssid, seeds[i].ssid, sizeof(dst->ssid));
        strlcpy(dst->password, seeds[i].password, sizeof(dst->password));
    }
    sort_profiles_locked();
    if (s_cfg.wifi_count > 0) {
        ESP_LOGI(TAG, "Seeded %u Wi-Fi profile(s) into on-chip NVS from wifi_secrets.h",
                 (unsigned)s_cfg.wifi_count);
    }
#else
    s_cfg.wifi_count = 0;
#endif
}

esp_err_t app_config_init(void)
{
    esp_err_t err = nvs_flash_init();
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "NVS init issue (%s), erasing and reinitializing", esp_err_to_name(err));
        ESP_RETURN_ON_ERROR(nvs_flash_erase(), TAG, "nvs_flash_erase failed");
        err = nvs_flash_init();
    }
    ESP_RETURN_ON_ERROR(err, TAG, "nvs_flash_init failed");

    if (s_cfg_mutex == NULL) {
        s_cfg_mutex = xSemaphoreCreateMutex();
        ESP_RETURN_ON_FALSE(s_cfg_mutex != NULL, ESP_ERR_NO_MEM, TAG, "mutex alloc failed");
    }

    xSemaphoreTake(s_cfg_mutex, portMAX_DELAY);
    memset(&s_cfg, 0, sizeof(s_cfg));
    s_cfg.mode = APP_MODE_BLE_HID; /* Safe default when no Wi-Fi profile is configured yet */

    nvs_handle_t h = 0;
    err = nvs_open(NVS_NAMESPACE, NVS_READWRITE, &h);
    if (err != ESP_OK) {
        xSemaphoreGive(s_cfg_mutex);
        return err;
    }

    uint8_t mode_val = 0;
    bool has_saved_mode = (nvs_get_u8(h, NVS_KEY_MODE, &mode_val) == ESP_OK);
    if (has_saved_mode && mode_val < APP_MODE_COUNT) {
        s_cfg.mode = (app_mode_t)mode_val;
    }

    uint8_t seeded = 0;
    bool already_seeded = (nvs_get_u8(h, NVS_KEY_SEEDED, &seeded) == ESP_OK && seeded == 1);

    nvs_wifi_blob_t blob;
    size_t blob_len = sizeof(blob);
    esp_err_t blob_err = nvs_get_blob(h, NVS_KEY_WIFI_BLOB, &blob, &blob_len);
    nvs_close(h);

    if (blob_err == ESP_OK && blob_len == sizeof(blob) &&
        blob.version == WIFI_BLOB_VERSION && blob.count <= APP_MAX_WIFI_PROFILES) {
        s_cfg.wifi_count = blob.count;
        memcpy(s_cfg.wifi_profiles, blob.profiles, sizeof(s_cfg.wifi_profiles));
        for (uint8_t i = 0; i < s_cfg.wifi_count; i++) {
            s_cfg.wifi_profiles[i].ssid[APP_SSID_MAX_LEN] = '\0';
            s_cfg.wifi_profiles[i].password[APP_PASS_MAX_LEN] = '\0';
        }
        sort_profiles_locked();
    } else if (!already_seeded) {
        apply_compile_time_seed_locked();
        if (s_cfg.wifi_count > 0) {
            if (!has_saved_mode) {
                s_cfg.mode = APP_MODE_WIFI_HID;
            }
            (void)save_wifi_blob_locked();
        }
    }

    ESP_LOGI(TAG, "Loaded NVS config: mode=%s, wifi_profiles=%u",
             app_mode_name(s_cfg.mode), (unsigned)s_cfg.wifi_count);
    xSemaphoreGive(s_cfg_mutex);
    return ESP_OK;
}

void app_config_get(app_config_t *out_cfg)
{
    if (out_cfg == NULL) {
        return;
    }
    xSemaphoreTake(s_cfg_mutex, portMAX_DELAY);
    *out_cfg = s_cfg;
    xSemaphoreGive(s_cfg_mutex);
}

app_mode_t app_config_get_mode(void)
{
    xSemaphoreTake(s_cfg_mutex, portMAX_DELAY);
    app_mode_t m = s_cfg.mode;
    xSemaphoreGive(s_cfg_mutex);
    return m;
}

esp_err_t app_config_set_mode(app_mode_t mode)
{
    ESP_RETURN_ON_FALSE(mode < APP_MODE_COUNT, ESP_ERR_INVALID_ARG, TAG, "invalid mode %d", (int)mode);

    xSemaphoreTake(s_cfg_mutex, portMAX_DELAY);
    nvs_handle_t h = 0;
    esp_err_t err = nvs_open(NVS_NAMESPACE, NVS_READWRITE, &h);
    if (err == ESP_OK) {
        err = nvs_set_u8(h, NVS_KEY_MODE, (uint8_t)mode);
        if (err == ESP_OK) {
            err = nvs_commit(h);
        }
        nvs_close(h);
    }
    if (err == ESP_OK) {
        s_cfg.mode = mode;
    }
    xSemaphoreGive(s_cfg_mutex);
    return err;
}

esp_err_t app_config_wifi_upsert(uint8_t priority, const char *ssid, const char *password, bool enabled)
{
    ESP_RETURN_ON_FALSE(ssid != NULL && ssid[0] != '\0', ESP_ERR_INVALID_ARG, TAG, "empty ssid");
    if (priority == 0) {
        priority = 1;
    } else if (priority > 99) {
        priority = 99;
    }
    if (password == NULL) {
        password = "";
    }

    xSemaphoreTake(s_cfg_mutex, portMAX_DELAY);
    int found = -1;
    for (int i = 0; i < s_cfg.wifi_count; i++) {
        if (strcmp(s_cfg.wifi_profiles[i].ssid, ssid) == 0) {
            found = i;
            break;
        }
    }

    if (found < 0) {
        if (s_cfg.wifi_count >= APP_MAX_WIFI_PROFILES) {
            xSemaphoreGive(s_cfg_mutex);
            return ESP_ERR_NO_MEM;
        }
        found = s_cfg.wifi_count++;
    }

    wifi_profile_t *p = &s_cfg.wifi_profiles[found];
    memset(p, 0, sizeof(*p));
    p->priority = priority;
    p->enabled = enabled;
    strlcpy(p->ssid, ssid, sizeof(p->ssid));
    strlcpy(p->password, password, sizeof(p->password));

    sort_profiles_locked();
    esp_err_t err = save_wifi_blob_locked();
    xSemaphoreGive(s_cfg_mutex);
    return err;
}

esp_err_t app_config_wifi_delete(const char *ssid)
{
    ESP_RETURN_ON_FALSE(ssid != NULL && ssid[0] != '\0', ESP_ERR_INVALID_ARG, TAG, "empty ssid");

    xSemaphoreTake(s_cfg_mutex, portMAX_DELAY);
    int found = -1;
    for (int i = 0; i < s_cfg.wifi_count; i++) {
        if (strcmp(s_cfg.wifi_profiles[i].ssid, ssid) == 0) {
            found = i;
            break;
        }
    }
    if (found < 0) {
        xSemaphoreGive(s_cfg_mutex);
        return ESP_ERR_NOT_FOUND;
    }

    for (int i = found; i < s_cfg.wifi_count - 1; i++) {
        s_cfg.wifi_profiles[i] = s_cfg.wifi_profiles[i + 1];
    }
    s_cfg.wifi_count--;
    memset(&s_cfg.wifi_profiles[s_cfg.wifi_count], 0, sizeof(wifi_profile_t));

    esp_err_t err = save_wifi_blob_locked();
    xSemaphoreGive(s_cfg_mutex);
    return err;
}

esp_err_t app_config_factory_reset(void)
{
    xSemaphoreTake(s_cfg_mutex, portMAX_DELAY);
    nvs_handle_t h = 0;
    esp_err_t err = nvs_open(NVS_NAMESPACE, NVS_READWRITE, &h);
    if (err == ESP_OK) {
        (void)nvs_erase_all(h);
        err = nvs_commit(h);
        nvs_close(h);
    }
    memset(&s_cfg, 0, sizeof(s_cfg));
    apply_compile_time_seed_locked();
    s_cfg.mode = (s_cfg.wifi_count > 0) ? APP_MODE_WIFI_HID : APP_MODE_BLE_HID;
    if (err == ESP_OK && s_cfg.wifi_count > 0) {
        err = save_wifi_blob_locked();
    }
    xSemaphoreGive(s_cfg_mutex);
    return err;
}
