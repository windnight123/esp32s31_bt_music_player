#pragma once
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "esp_err.h"
#include "board_config.h"

#ifdef __cplusplus
extern "C" {
#endif

/* Boot-time USB OTG (USB@HS) disk mode.
 *
 * The card is exported as raw MSC sectors to the USB host; the device never
 * mounts a filesystem on it in this mode. If no host enumerates the device
 * within APP_USB_DRIVE_PROBE_MS, the probe tears down USB and SDMMC so the
 * normal music player can own the card. A failed teardown never falls back
 * to playback (returns an error instead).
 */
esp_err_t usb_drive_try_boot(void);
bool usb_drive_is_active(void);

#ifdef __cplusplus
}
#endif
