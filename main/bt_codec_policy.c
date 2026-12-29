#include "bt_codec_policy.h"
#include <strings.h>

uint32_t bt_codec_policy_cap_bit(bt_codec_policy_t codec)
{
    switch (codec) {
    case BT_CODEC_POLICY_SBC: return BT_CODEC_CAP_SBC;
    case BT_CODEC_POLICY_AAC: return BT_CODEC_CAP_AAC;
    case BT_CODEC_POLICY_LHDC: return BT_CODEC_CAP_LHDC;
    default: return 0;
    }
}

bool bt_codec_policy_parse(const char *name, bt_codec_policy_t *out)
{
    if (name == NULL || out == NULL) return false;
    if (strcasecmp(name, "sbc") == 0) { *out = BT_CODEC_POLICY_SBC; return true; }
    if (strcasecmp(name, "aac") == 0) { *out = BT_CODEC_POLICY_AAC; return true; }
    if (strcasecmp(name, "lhdc") == 0) { *out = BT_CODEC_POLICY_LHDC; return true; }
    return false;
}

const char *bt_codec_policy_name(bt_codec_policy_t codec)
{
    switch (codec) {
    case BT_CODEC_POLICY_SBC: return "sbc";
    case BT_CODEC_POLICY_AAC: return "aac";
    case BT_CODEC_POLICY_LHDC: return "lhdc";
    default: return "unknown";
    }
}

bool bt_codec_policy_peer_supports(bt_codec_policy_t codec, uint32_t peer_mask)
{
    return (peer_mask & bt_codec_policy_cap_bit(codec)) != 0;
}

bt_codec_policy_t bt_codec_policy_next_fallback(bt_codec_policy_t wanted, uint32_t peer_mask)
{
    if (wanted >= BT_CODEC_POLICY_COUNT) return BT_CODEC_POLICY_COUNT;
    /* Strictly lower priority than the wanted codec, highest available first. */
    for (int c = (int)wanted - 1; c >= 0; c--) {
        if (bt_codec_policy_peer_supports((bt_codec_policy_t)c, peer_mask)) {
            return (bt_codec_policy_t)c;
        }
    }
    return BT_CODEC_POLICY_COUNT;
}
