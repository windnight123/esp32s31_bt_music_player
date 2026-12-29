#pragma once
#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

/* Start polling the onboard User KEY (IO43, active low) in normal mode.
 * Each debounced press toggles play/pause through the audio player task.
 * Must only be called on the normal-mode boot path. */
esp_err_t key_button_init(void);

#ifdef __cplusplus
}
#endif
