#pragma once
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Pure, hardware-independent helpers for the on-device player UI.
 * Kept free of ESP-IDF and LVGL headers so host tests can compile them directly. */

/* Formats milliseconds as "mm:ss", or "h:mm:ss" when >= 1 hour.
 * Always writes a NUL-terminated string (even for truncated buffers) and
 * returns the number of characters written (excluding the NUL). */
size_t ui_format_time(uint32_t ms, char *buf, size_t buf_size);

/* Progress percent (0..100) for a position/duration pair; 0 when duration is 0. */
int ui_progress_percent(uint32_t position_ms, uint32_t duration_ms);

/* Maps a slider position (0..100) to a seek target in milliseconds. */
uint32_t ui_slider_to_ms(int32_t value, uint32_t duration_ms);

/* Maps a playback position to a 0..100 slider value (rounded down). */
int32_t ui_ms_to_slider(uint32_t position_ms, uint32_t duration_ms);

/* Copies UTF-8 text into dst, truncating on a code point boundary so a
 * multi-byte character is never split in half. Returns true when truncated. */
bool ui_utf8_truncate(const char *src, char *dst, size_t dst_size);

/* Clamps an integer to [lo, hi]. */
int ui_clamp_int(int value, int lo, int hi);

/* Maps raw CST816 portrait coordinates (native_w x native_h) into LVGL
 * landscape coordinates (out_w x out_h), matching the esp_lcd_touch convention:
 * mirror_x / mirror_y are applied in native space first, then swap_xy. */
void ui_touch_map(uint16_t raw_x, uint16_t raw_y, uint16_t native_w, uint16_t native_h,
                  bool swap_xy, bool mirror_x, bool mirror_y, uint16_t out_w, uint16_t out_h,
                  uint16_t *out_x, uint16_t *out_y);

#ifdef __cplusplus
}
#endif
