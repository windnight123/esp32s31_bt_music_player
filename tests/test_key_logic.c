#include "key_logic.h"
#include <assert.h>
#include <stdio.h>

static void test_initial_levels(void)
{
    key_debounce_t d; key_debounce_init(&d);
    /* Released at boot: no event, stable stays released. */
    assert(!key_debounce_update(&d, false, 0, 30));
    assert(!key_debounce_update(&d, false, 100, 30));
    /* Pressed from before boot: must hold for debounce before firing once. */
    key_debounce_t h; key_debounce_init(&h);
    assert(!key_debounce_update(&h, true, 1000, 30));
    assert(!key_debounce_update(&h, true, 1029, 30));
    assert(key_debounce_update(&h, true, 1030, 30));
    assert(!key_debounce_update(&h, true, 2000, 30));
}

static void test_bounce_and_single_edge(void)
{
    key_debounce_t d; key_debounce_init(&d);
    assert(!key_debounce_update(&d, false, 0, 30));
    /* Contact bounce shorter than debounce must never produce an event. */
    assert(!key_debounce_update(&d, true, 10, 30));
    assert(!key_debounce_update(&d, false, 20, 30));
    assert(!key_debounce_update(&d, true, 25, 30));
    assert(!key_debounce_update(&d, true, 54, 30));
    assert(key_debounce_update(&d, true, 55, 30));
    /* Held key: only one press edge, no repeats. */
    for (uint32_t t = 60; t < 2000; t += 10) assert(!key_debounce_update(&d, true, t, 30));
    /* Release bounce must not re-trigger, and only a new debounced press fires. */
    assert(!key_debounce_update(&d, false, 2000, 30));
    assert(!key_debounce_update(&d, true, 2010, 30));
    assert(!key_debounce_update(&d, false, 2020, 30));
    assert(!key_debounce_update(&d, false, 2050, 30));
    assert(!key_debounce_update(&d, true, 2060, 30));
    assert(key_debounce_update(&d, true, 2090, 30));
    assert(!key_debounce_update(&d, true, 2095, 30));
}

static void test_release_and_timer_wrap(void)
{
    key_debounce_t d; key_debounce_init(&d);
    assert(!key_debounce_update(&d, false, 0xFFFFFFF0u, 30));
    assert(!key_debounce_update(&d, true, 0xFFFFFFF5u, 30));
    /* now wraps past 2^32; unsigned difference still measures 30 ms. */
    assert(!key_debounce_update(&d, true, 0x00000012u, 30));
    assert(key_debounce_update(&d, true, 0x00000013u, 30));
    /* Release is debounced too: not stable until 30 ms of steady release. */
    assert(!key_debounce_update(&d, false, 100, 30));
    assert(!key_debounce_update(&d, false, 129, 30));
    assert(!key_debounce_update(&d, false, 130, 30));
    assert(!key_debounce_update(&d, true, 200, 30));
    assert(key_debounce_update(&d, true, 230, 30));
    assert(!key_debounce_update(NULL, true, 230, 30));
}

int main(void)
{
    test_initial_levels();
    test_bounce_and_single_edge();
    test_release_and_timer_wrap();
    puts("test_key_logic PASS");
    return 0;
}