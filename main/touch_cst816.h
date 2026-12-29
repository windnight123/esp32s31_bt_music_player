#pragma once
#include <stdbool.h>
#include <stdint.h>
#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

/* CST816T/S capacitive touch controller on a dedicated I2C bus (7-bit addr 0x15).
 * Protocol cross-checked against Espressif esp_lcd_touch_cst816s 1.1.2:
 *   - touch data block starts at register 0x02: [num][xh][xl][yh][yl] (5 bytes)
 *   - chip/product id at register 0xA7
 *   - hardware reset: RST low for 200 ms, then high, then 200 ms settle
 * The driver is intentionally tiny (single touch point, polling mode) so it
 * does not pull in esp_lcd_touch or its Kconfig surface. */
typedef struct {
    bool pressed;
    uint16_t x;
    uint16_t y;
    uint8_t points;
} touch_point_t;

/* Pure parser for the 5-byte 0x02 data block. Exposed for host unit tests. */
bool touch_cst816_parse(const uint8_t raw[5], touch_point_t *out);

/* Initializes I2C and resets the controller. Bus init is required (returns
 * an error if that fails); the controller's chip-id probe is best-effort
 * because some CST816 variants only ACK after a touch event. */
esp_err_t touch_cst816_init(void);
/* True once the I2C bus and device handle are initialized (controller may
 * still be absent or only answer after a touch event). */
bool touch_cst816_ready(void);
/* True once the controller has ACKed and reported a chip id. */
bool touch_cst816_probed(void);
uint8_t touch_cst816_chip_id(void);
/* Number of TP_INT edge interrupts observed since boot (0 when no INT pin). */
uint32_t touch_cst816_irq_count(void);
/* Polls the controller once. Returns true and fills out when a finger is down. */
bool touch_cst816_read(touch_point_t *out);

#ifdef __cplusplus
}
#endif
