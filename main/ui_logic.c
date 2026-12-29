#include "ui_logic.h"
#include <stdio.h>
#include <string.h>

size_t ui_format_time(uint32_t ms, char *buf, size_t buf_size)
{
    if (buf == NULL || buf_size == 0) return 0;
    uint32_t total_s = ms / 1000U;
    uint32_t h = total_s / 3600U;
    uint32_t m = (total_s % 3600U) / 60U;
    uint32_t s = total_s % 60U;
    int n;
    if (h > 0) {
        n = snprintf(buf, buf_size, "%u:%02u:%02u", (unsigned)h, (unsigned)m, (unsigned)s);
    } else {
        n = snprintf(buf, buf_size, "%02u:%02u", (unsigned)m, (unsigned)s);
    }
    if (n < 0) { buf[0] = '\0'; return 0; }
    if ((size_t)n >= buf_size) return buf_size - 1;
    return (size_t)n;
}

int ui_progress_percent(uint32_t position_ms, uint32_t duration_ms)
{
    if (duration_ms == 0) return 0;
    if (position_ms >= duration_ms) return 100;
    return (int)(((uint64_t)position_ms * 100ULL) / (uint64_t)duration_ms);
}

uint32_t ui_slider_to_ms(int32_t value, uint32_t duration_ms)
{
    if (value <= 0 || duration_ms == 0) return 0;
    if (value >= 100) return duration_ms > 0 ? duration_ms - 1U : 0U;
    return (uint32_t)(((uint64_t)duration_ms * (uint64_t)value) / 100ULL);
}

int32_t ui_ms_to_slider(uint32_t position_ms, uint32_t duration_ms)
{
    if (duration_ms == 0) return 0;
    if (position_ms >= duration_ms) return 100;
    return (int32_t)(((uint64_t)position_ms * 100ULL) / (uint64_t)duration_ms);
}

bool ui_utf8_truncate(const char *src, char *dst, size_t dst_size)
{
    if (dst == NULL || dst_size == 0) return src != NULL;
    if (src == NULL) { dst[0] = '\0'; return false; }
    size_t len = strlen(src);
    if (len < dst_size) {
        memcpy(dst, src, len + 1);
        return false;
    }
    /* Need to cut. dst_size-1 is the first byte index that does not fit.
     * If that byte is a UTF-8 continuation byte (10xxxxxx), the cut would
     * split a multi-byte character: walk back to its lead byte and drop the
     * whole character. ASCII or a lead byte at that index is a clean cut. */
    size_t keep = dst_size - 1;
    if ((((unsigned char)src[keep]) & 0xC0U) == 0x80U) {
        while (keep > 0 && (((unsigned char)src[keep]) & 0xC0U) == 0x80U) keep--;
    }
    memcpy(dst, src, keep);
    dst[keep] = '\0';
    return true;
}

int ui_clamp_int(int value, int lo, int hi)
{
    if (value < lo) return lo;
    if (value > hi) return hi;
    return value;
}

void ui_touch_map(uint16_t raw_x, uint16_t raw_y, uint16_t native_w, uint16_t native_h,
                  bool swap_xy, bool mirror_x, bool mirror_y, uint16_t out_w, uint16_t out_h,
                  uint16_t *out_x, uint16_t *out_y)
{
    int32_t x = raw_x;
    int32_t y = raw_y;
    if (mirror_x) x = (int32_t)native_w - 1 - x;
    if (mirror_y) y = (int32_t)native_h - 1 - y;
    if (swap_xy) {
        int32_t t = x;
        x = y;
        y = t;
    }
    if (x < 0) x = 0;
    if (y < 0) y = 0;
    if (x >= out_w) x = out_w - 1;
    if (y >= out_h) y = out_h - 1;
    if (out_x != NULL) *out_x = (uint16_t)x;
    if (out_y != NULL) *out_y = (uint16_t)y;
}
