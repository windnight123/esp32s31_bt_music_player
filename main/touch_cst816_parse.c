#include "touch_cst816.h"
#include <string.h>

/* Pure parser for the 5-byte CST816 touch data block starting at register 0x02:
 *   byte0: bits[3:0] finger count (high nibble is gesture/event on CST816T/S)
 *   byte1/2: X = ((byte1 & 0x0F) << 8) | byte2
 *   byte3/4: Y = ((byte3 & 0x0F) << 8) | byte4
 * Kept in its own IDF-free translation unit so host unit tests compile the exact
 * same function linked into the firmware. */
bool touch_cst816_parse(const uint8_t raw[5], touch_point_t *out)
{
    if (raw == NULL || out == NULL) return false;
    memset(out, 0, sizeof(*out));
    uint8_t num = raw[0] & 0x0FU;
    out->points = num;
    if (num == 0) return false;
    out->pressed = true;
    out->x = (uint16_t)(((uint16_t)(raw[1] & 0x0FU) << 8) | raw[2]);
    out->y = (uint16_t)(((uint16_t)(raw[3] & 0x0FU) << 8) | raw[4]);
    return true;
}
