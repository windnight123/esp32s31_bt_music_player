#pragma once
#include <stdbool.h>
#include <stdint.h>
#include "esp_err.h"
#include "lvgl.h"

#ifdef __cplusplus
extern "C" {
#endif

/* Thin LVGL 9 port for the ST7789 240x320 SPI panel + CST816 touch.
 * Hardware pins and timing live in board_config.h (single source of truth). */

/* Initializes SPI, the ST7789 panel, LVGL, the display/indev glue and starts
 * the LVGL task. Safe to call once from app_main (normal boot path only). */
esp_err_t display_port_init(void);

/* Takes/releases the LVGL API mutex. All lv_* calls outside the LVGL task
 * must be wrapped. Returns false on timeout. */
bool display_port_lock(uint32_t timeout_ms);
void display_port_unlock(void);

/* Status snapshot for diagnostics/NDJSON. */
typedef struct {
    bool initialized;
    bool touch_ready;
    bool touch_probed;
    uint32_t touch_irq_count;
    bool backlight_on;
    uint8_t touch_chip_id;
    uint32_t flush_count;
    uint32_t flush_errors;
    uint32_t lv_timer_max_ms;
    uint32_t timer_calls;
    uint32_t flush_done_calls;
    uint32_t pclk_hz;
    int spi_mode;
    /* Actual GPIO input levels read back after init (diagnostics for wiring). */
    int bl_level;
    int sclk_level;
    int mosi_level;
    int cs_level;
    int dc_level;
    int rst_level;
    char panel[16];
    char touch[16];
} display_port_status_t;

void display_port_get_status(display_port_status_t *out);

/* Turns the panel backlight (if a GPIO is configured) on or off. */
void display_port_backlight(bool on);

/* Writes a solid RGB565 color to the whole panel, bypassing LVGL.
 * Used to distinguish panel/SPI issues from LVGL rendering issues. */
esp_err_t display_port_fill_color(uint16_t rgb565);
/* Reconfigures the SPI panel IO mode (0..3) and re-runs the full ST7789 init. */
esp_err_t display_port_set_spi_mode(int mode, uint32_t pclk_hz);

#ifdef __cplusplus
}
#endif
