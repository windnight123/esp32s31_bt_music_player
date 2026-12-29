#pragma once
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

/* Small persistent settings in NVS namespace "music_player":
 *   - volume (u8, 0..100)
 *   - preferred_codec (string: "lhdc"/"aac"/"sbc")
 *   - bonded/known Bluetooth devices (blob list: address + name)
 * The native Bluedroid bond keys are stored by Bluedroid itself in NVS
 * ("bt_config.conf"); this store only keeps our selection/UI convenience list. */

typedef struct {
    char address[18];  /* "AA:BB:CC:DD:EE:FF" */
    char name[128];
} settings_bt_device_t;

esp_err_t settings_store_init(void);

/* Volume */
esp_err_t settings_store_get_volume(int *out);          /* ESP_ERR_NOT_FOUND if never saved */
esp_err_t settings_store_set_volume(int volume);        /* clamps 0..100 */

/* Preferred codec name ("lhdc"/"aac"/"sbc") */
esp_err_t settings_store_get_codec(char *buf, size_t buf_len); /* ESP_ERR_NOT_FOUND if unset */
esp_err_t settings_store_set_codec(const char *name);

/* Known / bonded-equivalent device list (our UI history list). */
int settings_store_get_devices(settings_bt_device_t *out, int max_count);
esp_err_t settings_store_remember_device(const char *address, const char *name);

/* Optional last connected device address. */
esp_err_t settings_store_get_last_device(char *addr, size_t len);
esp_err_t settings_store_set_last_device(const char *addr);

#ifdef __cplusplus
}
#endif
