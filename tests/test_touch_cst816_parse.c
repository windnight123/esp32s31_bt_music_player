#include <assert.h>
#include <stdio.h>
#include <string.h>
#include "touch_cst816.h"

static void test_parse(void)
{
    touch_point_t tp;
    /* finger down at x=0x123, y=0x045 with high-nibble event bits set */
    uint8_t raw_down[5] = {0x61, 0x01, 0x23, 0x00, 0x45};
    assert(touch_cst816_parse(raw_down, &tp));
    assert(tp.pressed && tp.points == 1 && tp.x == 0x123 && tp.y == 0x045);

    /* no finger: count nibble zero even if gesture nibble is nonzero */
    uint8_t raw_up[5] = {0x50, 0x01, 0x23, 0x00, 0x45};
    assert(!touch_cst816_parse(raw_up, &tp));
    assert(!tp.pressed && tp.points == 0);

    uint8_t raw_zero[5] = {0};
    assert(!touch_cst816_parse(raw_zero, &tp));
    assert(!tp.pressed);

    /* max 12-bit coordinates */
    uint8_t raw_max[5] = {0x01, 0x0F, 0xFF, 0x0F, 0xFF};
    assert(touch_cst816_parse(raw_max, &tp));
    assert(tp.x == 4095 && tp.y == 4095);

    /* high bits above bit 11 are masked out of the coordinate nibbles */
    uint8_t raw_mask[5] = {0x01, 0xFF, 0xFF, 0xFF, 0xFF};
    assert(touch_cst816_parse(raw_mask, &tp));
    assert(tp.x == 4095 && tp.y == 4095);

    /* multiple fingers: still returns a pressed point */
    uint8_t raw_two[5] = {0x02, 0x00, 0x10, 0x00, 0x20};
    assert(touch_cst816_parse(raw_two, &tp));
    assert(tp.pressed && tp.points == 2 && tp.x == 16 && tp.y == 32);

    assert(!touch_cst816_parse(NULL, &tp));
    assert(!touch_cst816_parse(raw_down, NULL));
}

int main(void)
{
    test_parse();
    printf("test_touch_cst816_parse: ALL PASS\n");
    return 0;
}
