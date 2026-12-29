#pragma once
#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Pure, hardware-independent active-low button debounce + press-edge detector.
 * Kept free of ESP-IDF headers so it can be exercised by host unit tests. */
typedef struct {
    uint32_t raw_change_ms;
    bool raw_last;
    bool stable_pressed;
    bool started;
} key_debounce_t;

void key_debounce_init(key_debounce_t *d);
/* Feed one sample. Returns true exactly once per debounced release->press edge. */
bool key_debounce_update(key_debounce_t *d, bool raw_pressed, uint32_t now_ms, uint32_t debounce_ms);

#ifdef __cplusplus
}
#endif
