#include <assert.h>
#include <stdio.h>
#include <string.h>
#include "bt_codec_policy.h"

static void test_default(void)
{
    assert(BT_CODEC_POLICY_DEFAULT == BT_CODEC_POLICY_LHDC);
    assert(bt_codec_policy_cap_bit(BT_CODEC_POLICY_SBC) == BT_CODEC_CAP_SBC);
    assert(bt_codec_policy_cap_bit(BT_CODEC_POLICY_AAC) == BT_CODEC_CAP_AAC);
    assert(bt_codec_policy_cap_bit(BT_CODEC_POLICY_LHDC) == BT_CODEC_CAP_LHDC);
}

static void test_parse(void)
{
    bt_codec_policy_t p;
    assert(bt_codec_policy_parse("lhdc", &p) && p == BT_CODEC_POLICY_LHDC);
    assert(bt_codec_policy_parse("AAC", &p) && p == BT_CODEC_POLICY_AAC);
    assert(bt_codec_policy_parse("Sbc", &p) && p == BT_CODEC_POLICY_SBC);
    assert(!bt_codec_policy_parse("ldac", &p));
    assert(!bt_codec_policy_parse(NULL, &p));
    assert(!bt_codec_policy_parse("sbc", NULL));
    assert(strcmp(bt_codec_policy_name(BT_CODEC_POLICY_LHDC), "lhdc") == 0);
    assert(strcmp(bt_codec_policy_name(BT_CODEC_POLICY_AAC), "aac") == 0);
    assert(strcmp(bt_codec_policy_name(BT_CODEC_POLICY_SBC), "sbc") == 0);
}

static void test_fallback(void)
{
    /* Peer supports everything: from LHDC fall back to AAC next (strictly lower). */
    assert(bt_codec_policy_next_fallback(BT_CODEC_POLICY_LHDC, BT_CODEC_CAP_SBC | BT_CODEC_CAP_AAC | BT_CODEC_CAP_LHDC) == BT_CODEC_POLICY_AAC);
    /* Peer supports only SBC: LHDC -> SBC directly. */
    assert(bt_codec_policy_next_fallback(BT_CODEC_POLICY_LHDC, BT_CODEC_CAP_SBC) == BT_CODEC_POLICY_SBC);
    /* Peer supports SBC+AAC but not LHDC: same result from LHDC wanted. */
    assert(bt_codec_policy_next_fallback(BT_CODEC_POLICY_LHDC, BT_CODEC_CAP_SBC | BT_CODEC_CAP_AAC) == BT_CODEC_POLICY_AAC);
    /* From AAC: only SBC is strictly lower. */
    assert(bt_codec_policy_next_fallback(BT_CODEC_POLICY_AAC, BT_CODEC_CAP_SBC | BT_CODEC_CAP_AAC | BT_CODEC_CAP_LHDC) == BT_CODEC_POLICY_SBC);
    /* From AAC with no SBC advertised: none. */
    assert(bt_codec_policy_next_fallback(BT_CODEC_POLICY_AAC, BT_CODEC_CAP_AAC | BT_CODEC_CAP_LHDC) == BT_CODEC_POLICY_COUNT);
    /* From SBC: nothing lower. */
    assert(bt_codec_policy_next_fallback(BT_CODEC_POLICY_SBC, BT_CODEC_CAP_SBC | BT_CODEC_CAP_AAC | BT_CODEC_CAP_LHDC) == BT_CODEC_POLICY_COUNT);
    /* Empty peer mask: none. */
    assert(bt_codec_policy_next_fallback(BT_CODEC_POLICY_LHDC, 0) == BT_CODEC_POLICY_COUNT);
    /* Peer only LHDC, wanted LHDC: no *lower* supported codec. */
    assert(bt_codec_policy_next_fallback(BT_CODEC_POLICY_LHDC, BT_CODEC_CAP_LHDC) == BT_CODEC_POLICY_COUNT);
}

static void test_peer_supports(void)
{
    assert(bt_codec_policy_peer_supports(BT_CODEC_POLICY_LHDC, BT_CODEC_CAP_LHDC));
    assert(!bt_codec_policy_peer_supports(BT_CODEC_POLICY_LHDC, BT_CODEC_CAP_SBC | BT_CODEC_CAP_AAC));
    assert(bt_codec_policy_peer_supports(BT_CODEC_POLICY_AAC, BT_CODEC_CAP_AAC));
    assert(!bt_codec_policy_peer_supports(BT_CODEC_POLICY_AAC, BT_CODEC_CAP_SBC));
}

int main(void)
{
    test_default();
    test_parse();
    test_fallback();
    test_peer_supports();
    printf("test_bt_codec_policy: ALL PASS\n");
    return 0;
}
