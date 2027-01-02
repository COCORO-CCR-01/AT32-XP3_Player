/*
 * Combined ESP32-P4 firmware entry point.
 *
 * The XPK reader/launcher uses the RGB888 full-frame transpose display path;
 * the lyrics screen uses its original RGB565 + PPA path.  They cannot own the
 * DSI panel at the same time, so the launcher switches apps by storing a tiny
 * NVS mode and rebooting into the chosen app.  Both apps share one binary and
 * one copy of the large lyrics_font_24/40 glyph arrays.
 */
#include "app_entry.h"

#include "esp_err.h"
#include "esp_log.h"
#include "nvs.h"
#include "nvs_flash.h"

static const char *TAG = "app_entry";

void lyrics_app_main(void);
void xpk_app_main(void);

static nvs_handle_t open_mode_nvs(nvs_open_mode_t mode)
{
    nvs_handle_t handle = 0;
    if (nvs_open("xp3boot", mode, &handle) != ESP_OK) {
        return 0;
    }
    return handle;
}

void app_mode_set(uint8_t mode)
{
    nvs_handle_t handle = open_mode_nvs(NVS_READWRITE);
    if (!handle) {
        ESP_LOGE(TAG, "cannot open xp3boot NVS for write");
        return;
    }
    esp_err_t err = nvs_set_u8(handle, "mode", mode);
    if (err == ESP_OK) {
        err = nvs_commit(handle);
    }
    nvs_close(handle);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "failed to persist boot mode %u: %s", mode, esp_err_to_name(err));
    }
}

static uint8_t read_boot_mode(void)
{
    nvs_handle_t handle = open_mode_nvs(NVS_READONLY);
    if (!handle) {
        return APP_MODE_LAUNCHER;
    }
    uint8_t mode = APP_MODE_LAUNCHER;
    esp_err_t err = nvs_get_u8(handle, "mode", &mode);
    nvs_close(handle);
    if (err != ESP_OK) {
        return APP_MODE_LAUNCHER;
    }
    return mode == APP_MODE_LYRICS ? APP_MODE_LYRICS : APP_MODE_LAUNCHER;
}

void app_main(void)
{
    esp_err_t err = nvs_flash_init();
    if (err == ESP_ERR_NVS_NO_FREE_PAGES || err == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        nvs_flash_erase();
        err = nvs_flash_init();
    }
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "NVS init failed: %s", esp_err_to_name(err));
    }

    uint8_t mode = read_boot_mode();
    if (mode == APP_MODE_LYRICS) {
        ESP_LOGI(TAG, "booting lyrics screen");
        lyrics_app_main();
    } else {
        ESP_LOGI(TAG, "booting launcher / XPK reader");
        xpk_app_main();
    }
}
