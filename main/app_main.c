#include <stdio.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "nvs_flash.h"
#include "esp_log.h"
#include "esp_err.h"
#include "cJSON.h"
#include "board_config.h"
#include "protocol.h"
#include "audio_player.h"
#include "music_library.h"
#include "bt_audio.h"
#include "status_led.h"
#include "usb_drive.h"
#include "key_button.h"
#include "display_port.h"
#include "touch_cst816.h"
#include "player_ui.h"
#include "settings_store.h"

static const char *TAG = "app_main";

void app_main(void)
{
    ESP_LOGI(TAG, "booting %s %s", APP_BOARD_NAME, APP_FW_VERSION);

    /* Boot arbitration happens before any player service exists. If a USB host
     * enumerates USB@HS (OTG) during the probe window, the microSD belongs to
     * that host alone and no music/Bluetooth/control/LED/key business runs. */
    esp_err_t mode_err = usb_drive_try_boot();
    if (usb_drive_is_active()) {
        ESP_LOGI(TAG, "boot complete: USB OTG disk mode (normal player services disabled)");
        return;
    }
    if (mode_err != ESP_OK) {
        ESP_LOGE(TAG, "USB drive probe teardown failed (%s); normal mode not started", esp_err_to_name(mode_err));
        return;
    }
    ESP_LOGI(TAG, "boot mode: normal music player");

    esp_err_t ret = nvs_flash_init();
    if (ret == ESP_ERR_NVS_NO_FREE_PAGES || ret == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        ESP_ERROR_CHECK(nvs_flash_erase());
        ret = nvs_flash_init();
    }
    ESP_ERROR_CHECK(ret);
    ESP_ERROR_CHECK(settings_store_init());

    ESP_ERROR_CHECK(protocol_init());
    ESP_ERROR_CHECK(audio_player_init());
    ESP_ERROR_CHECK(music_library_init());
    ret = bt_audio_init();
    if (ret != ESP_OK) ESP_LOGE(TAG, "Bluetooth init failed: %s", esp_err_to_name(ret));
    protocol_start();
    ret = status_led_init();
    if (ret != ESP_OK) ESP_LOGW(TAG, "status LED init failed: %s", esp_err_to_name(ret));
    ret = key_button_init();
    if (ret != ESP_OK) ESP_LOGE(TAG, "KEY button init failed: %s", esp_err_to_name(ret));

    /* External ST7789 + CST816 panel. Display failures are non-fatal: audio,
     * Bluetooth, USB MSC and the serial/web control paths keep working. */
    ret = touch_cst816_init();
    if (ret != ESP_OK) ESP_LOGW(TAG, "CST816 touch init failed: %s", esp_err_to_name(ret));
    ret = display_port_init();
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "display init failed: %s", esp_err_to_name(ret));
    } else {
        if (display_port_lock(1000)) {
            ret = player_ui_init();
            display_port_unlock();
        } else {
            ret = ESP_ERR_TIMEOUT;
        }
        if (ret != ESP_OK) ESP_LOGE(TAG, "player UI init failed: %s", esp_err_to_name(ret));
        display_port_backlight(true);
    }

    /* USB secondary console stays available for fatal panic traces, but normal
     * INFO/WARN logs are silenced so they never interleave with NDJSON frames.
     * Bring-up details go out over NDJSON in the display_state event below. */
    esp_log_level_set("*", ESP_LOG_NONE);
    esp_log_level_set("a2dp_codec", ESP_LOG_INFO);
    esp_log_level_set("bt_audio", ESP_LOG_INFO);
    esp_log_level_set("display_port", ESP_LOG_ERROR);

    cJSON *dd = cJSON_CreateObject();
    display_port_status_t disp_st;
    display_port_get_status(&disp_st);
    cJSON_AddBoolToObject(dd, "initialized", disp_st.initialized);
    cJSON_AddBoolToObject(dd, "touch_ready", disp_st.touch_ready);
    cJSON_AddBoolToObject(dd, "touch_probed", disp_st.touch_probed);
    cJSON_AddBoolToObject(dd, "backlight_on", disp_st.backlight_on);
    cJSON_AddNumberToObject(dd, "touch_chip_id", disp_st.touch_chip_id);
    protocol_emit_event("display_state", dd);

    cJSON *d = cJSON_CreateObject();
    cJSON_AddStringToObject(d, "project", "esp32s31_bt_music_player");
    cJSON_AddStringToObject(d, "firmware_version", APP_FW_VERSION);
    cJSON_AddNumberToObject(d, "protocol_version", APP_PROTOCOL_VERSION);
    cJSON_AddStringToObject(d, "board", APP_BOARD_NAME);
    protocol_emit_event("ready", d);
    ESP_LOGI(TAG, "boot complete");
}
