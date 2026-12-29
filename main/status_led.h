#pragma once
#include <stdbool.h>
#include <stdint.h>
#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct {
    bool initialized;
    bool sd_mounted;
    bool bt_connected;
    bool playing;
    bool lit;
    char color[6];     /* "red" when microSD is not mounted, "green" when mounted */
    char pattern[8];   /* "fast", "slow" or "solid" */
    uint32_t tx_errors;
} status_led_status_t;

esp_err_t status_led_init(void);
void status_led_get_status(status_led_status_t *out);

#ifdef __cplusplus
}
#endif
