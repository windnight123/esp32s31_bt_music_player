#include <assert.h>
#include <stdio.h>
#include <string.h>
#include "ui_logic.h"

static void test_time(void)
{
    char b[16];
    assert(ui_format_time(0, b, sizeof(b)) == 5 && strcmp(b, "00:00") == 0);
    assert(ui_format_time(999, b, sizeof(b)) == 5 && strcmp(b, "00:00") == 0);
    assert(ui_format_time(1000, b, sizeof(b)) == 5 && strcmp(b, "00:01") == 0);
    assert(ui_format_time(61000, b, sizeof(b)) == 5 && strcmp(b, "01:01") == 0);
    assert(ui_format_time(3599000, b, sizeof(b)) == 5 && strcmp(b, "59:59") == 0);
    assert(ui_format_time(3600000, b, sizeof(b)) == 7 && strcmp(b, "1:00:00") == 0);
    assert(ui_format_time(3661000, b, sizeof(b)) == 7 && strcmp(b, "1:01:01") == 0);
    /* truncation must still NUL-terminate */
    char small[4];
    assert(ui_format_time(3661000, small, sizeof(small)) == 3);
    assert(strcmp(small, "1:0") == 0);
    assert(ui_format_time(5, NULL, 0) == 0);
}

static void test_progress(void)
{
    assert(ui_progress_percent(0, 0) == 0);
    assert(ui_progress_percent(1000, 0) == 0);
    assert(ui_progress_percent(0, 1000) == 0);
    assert(ui_progress_percent(500, 1000) == 50);
    assert(ui_progress_percent(1000, 1000) == 100);
    assert(ui_progress_percent(2000, 1000) == 100);
    assert(ui_progress_percent(1, 3) == 33);
}

static void test_slider(void)
{
    assert(ui_slider_to_ms(0, 180000) == 0);
    assert(ui_slider_to_ms(50, 180000) == 90000);
    assert(ui_slider_to_ms(100, 180000) == 179999);
    assert(ui_slider_to_ms(50, 0) == 0);
    assert(ui_slider_to_ms(-5, 180000) == 0);
    assert(ui_ms_to_slider(0, 180000) == 0);
    assert(ui_ms_to_slider(90000, 180000) == 50);
    assert(ui_ms_to_slider(180000, 180000) == 100);
    assert(ui_ms_to_slider(1000, 0) == 0);
    /* round-trip is within 1% */
    for (int p = 0; p <= 99; p++) {
        uint32_t ms = ui_slider_to_ms(p, 240000);
        int32_t back = ui_ms_to_slider(ms, 240000);
        assert(back >= p && back <= p + 1);
    }
}

static void test_utf8(void)
{
    char out[8];
    assert(!ui_utf8_truncate("abc", out, sizeof(out)) && strcmp(out, "abc") == 0);
    /* "中" is 3 bytes; dst 8 -> keep 7 bytes: "中中" (6 bytes) + NUL fits cleanly */
    assert(!ui_utf8_truncate("中中", out, sizeof(out)) && strcmp(out, "中中") == 0);
    /* "中中中" = 9 bytes > 7: must cut on boundary to 6 bytes (2 chars), not 7 */
    assert(ui_utf8_truncate("中中中", out, sizeof(out)) && strcmp(out, "中中") == 0);
    char out4[4]; /* keep 3 bytes: exactly one 3-byte char */
    assert(ui_utf8_truncate("中中", out4, sizeof(out4)) && strcmp(out4, "中") == 0);
    char out3[3]; /* keep 2 bytes: cannot fit a 3-byte char -> empty */
    assert(ui_utf8_truncate("中", out3, sizeof(out3)) && strcmp(out3, "") == 0);
    char out2[2];
    assert(ui_utf8_truncate("abc", out2, sizeof(out2)) && strcmp(out2, "a") == 0);
    assert(!ui_utf8_truncate(NULL, out, sizeof(out)) && strcmp(out, "") == 0);
}

static void test_touch_map(void)
{
    uint16_t x = 0, y = 0;
    /* landscape: swap_xy=true, mirror_x=true, mirror_y=false on 240x320 native */
    ui_touch_map(0, 0, 240, 320, true, true, false, 320, 240, &x, &y);
    assert(x == 0 && y == 239);
    ui_touch_map(239, 319, 240, 320, true, true, false, 320, 240, &x, &y);
    assert(x == 319 && y == 0);
    /* mirror_x happens in native space before swap: x'=239-x, then (x,y)=(y',x') */
    ui_touch_map(10, 50, 240, 320, true, true, false, 320, 240, &x, &y);
    assert(x == 50 && y == 229);
    /* no mirror: raw x becomes y */
    ui_touch_map(10, 50, 240, 320, true, false, false, 320, 240, &x, &y);
    assert(x == 50 && y == 10);
    /* swap happens before the final clamp: raw (500,500) -> mirror_x x'=-261 ->
     * swapped (x,y)=(500,-261) -> clamp to (319,0). */
    ui_touch_map(500, 500, 240, 320, true, true, false, 320, 240, &x, &y);
    assert(x == 319 && y == 0);
    ui_touch_map(65535, 65535, 240, 320, true, true, false, 320, 240, &x, &y);
    assert(x == 319 && y == 0);
}

static void test_clamp(void)
{
    assert(ui_clamp_int(-1, 0, 100) == 0);
    assert(ui_clamp_int(50, 0, 100) == 50);
    assert(ui_clamp_int(101, 0, 100) == 100);
}

int main(void)
{
    test_time();
    test_progress();
    test_slider();
    test_utf8();
    test_touch_map();
    test_clamp();
    printf("test_ui_logic: ALL PASS\n");
    return 0;
}
