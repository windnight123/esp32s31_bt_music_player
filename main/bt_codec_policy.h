#pragma once
#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Pure codec preference policy (no IDF / Bluedroid dependencies). */

typedef enum {
    BT_CODEC_POLICY_SBC = 0,
    BT_CODEC_POLICY_AAC = 1,
    BT_CODEC_POLICY_LHDC = 2,
    BT_CODEC_POLICY_COUNT
} bt_codec_policy_t;

/* Default preferred codec on a fresh device: LHDC first. */
#define BT_CODEC_POLICY_DEFAULT BT_CODEC_POLICY_LHDC

/* Peer capability bits (same encoding as bt_audio's peer_caps_mask). */
#define BT_CODEC_CAP_SBC  (1U << 0)
#define BT_CODEC_CAP_AAC  (1U << 1)
#define BT_CODEC_CAP_LHDC (1U << 2)

uint32_t bt_codec_policy_cap_bit(bt_codec_policy_t codec);
bool bt_codec_policy_parse(const char *name, bt_codec_policy_t *out);
const char *bt_codec_policy_name(bt_codec_policy_t codec);

/* Given the currently wanted codec and the peer's advertised capability mask,
 * returns the next codec to try (strictly lower priority: LHDC > AAC > SBC),
 * or BT_CODEC_POLICY_COUNT when no lower-priority supported codec exists.
 * The preferred codec itself is never returned unless it is the only choice
 * and strictly lower logic does not apply; callers use this only on failure. */
bt_codec_policy_t bt_codec_policy_next_fallback(bt_codec_policy_t wanted, uint32_t peer_mask);

/* Returns true when the peer advertises the given codec. */
bool bt_codec_policy_peer_supports(bt_codec_policy_t codec, uint32_t peer_mask);

#ifdef __cplusplus
}
#endif
