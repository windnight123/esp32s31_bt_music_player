#include "key_logic.h"
#include <string.h>

void key_debounce_init(key_debounce_t *d)
{
    if (d != NULL) memset(d, 0, sizeof(*d));
}

bool key_debounce_update(key_debounce_t *d, bool raw_pressed, uint32_t now_ms, uint32_t debounce_ms)
{
    if (d == NULL) return false;
    if (!d->started) {
        /* First sample only establishes the reference level: a key held from
         * before boot must still satisfy the debounce interval before firing. */
        d->started = true;
        d->raw_last = raw_pressed;
        d->stable_pressed = false;
        d->raw_change_ms = now_ms;
        return false;
    }
    if (raw_pressed != d->raw_last) {
        d->raw_last = raw_pressed;
        d->raw_change_ms = now_ms;
        return false;
    }
    if (d->raw_last != d->stable_pressed && (uint32_t)(now_ms - d->raw_change_ms) >= debounce_ms) {
        d->stable_pressed = d->raw_last;
        return d->stable_pressed;
    }
    return false;
}
