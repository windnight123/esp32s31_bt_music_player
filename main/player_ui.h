#pragma once
#include <stdbool.h>
#include <stdint.h>
#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

/* Builds the LVGL player screen and starts the UI refresh timer.
 * Must be called from the LVGL task context (or while holding display_port_lock). */
esp_err_t player_ui_init(void);
uint32_t player_ui_refresh_calls(void);

/* Optional external hooks: when the phone/PC side changes volume or Bluetooth
 * state, the UI picks it up on its next refresh automatically. */

#ifdef __cplusplus
}
#endif
