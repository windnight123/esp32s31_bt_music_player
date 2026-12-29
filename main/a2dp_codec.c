#include "a2dp_codec.h"

#include <inttypes.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/semphr.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "sdkconfig.h"
#include "esp_timer.h"
#include "esp_a2dp_api.h"
#include "esp_audio_enc.h"
#include "esp_aac_enc.h"
#include "esp_sbc_enc.h"
#include "lhdcv5_enc.h"

#include "audio_player.h"
#include "board_config.h"

static const char *TAG = "a2dp_codec";

#define CODEC_MTU_OVERHEAD 50U
#define CODEC_AAC_BITRATE_DEFAULT 128000U
#define CODEC_LHDC_BITRATE 400000U
#define CODEC_LHDC_FRAME_SAMPLES 240U
#define CODEC_LHDC_QUALITY LHDC_QUALITY_LOW
#define CODEC_TX_PACKET_MAX 4096U

/* LHDC V5 A2DP vendor codec information element (Savitech/HWA). */
static const uint8_t LHDC_VENDOR_ID[4] = {0x3A, 0x05, 0x00, 0x00};
static const uint8_t LHDC_CODEC_ID[2] = {0x35, 0x4C};
#define LHDC_V_RATE_44100  0x20
#define LHDC_V_RATE_48000  0x10
#define LHDC_V_BIT16       0x04
#define LHDC_V_BIT24       0x02
#define LHDC_V_MAX_1000K   0x00
#define LHDC_V_MAX_400K    0x10
#define LHDC_V_MAX_500K    0x20
#define LHDC_V_MAX_900K    0x30
#define LHDC_V_MIN_64K     0x00
#define LHDC_V_MIN_160K    0x40
#define LHDC_V_MIN_256K    0x80
#define LHDC_V_MIN_400K    0xC0
#define LHDC_V_VER_1       0x01
#define LHDC_V_FRAME_5MS   0x10

typedef struct {
    bt_codec_t codec;
    uint32_t sample_rate;
    uint16_t channels;
    uint32_t bitrate;
    uint16_t frame_samples;
    uint16_t sbc_bitpool;
    uint8_t sbc_ch_mode;
    uint8_t sbc_blocks;
    uint8_t sbc_subbands;
    uint8_t sbc_alloc;
} codec_cfg_t;

static SemaphoreHandle_t s_lock;
static SemaphoreHandle_t s_idle_sem;
static TaskHandle_t s_task;
static bool s_vendor_ops_registered;
static atomic_bool s_stream_on;
static atomic_uint s_bytes_supplied;
static atomic_uint s_underruns;
static atomic_uint s_packets_sent;
static atomic_uint s_send_errors;
static atomic_int s_debug_stage;
static atomic_int s_open_error;
static atomic_int s_enc_in_sz;
static atomic_int s_enc_out_sz;
static atomic_ullong s_enc_us_sum;
static atomic_ullong s_enc_us_max;
static atomic_uint s_enc_us_count;
static atomic_int s_tx_core;
static atomic_ullong s_send_us_sum;
static atomic_ullong s_send_us_max;
static atomic_uint s_send_us_count;
static bt_codec_t s_wanted = BT_CODEC_LHDC;   /* default: prefer LHDC, fallback AAC/SBC */
static bool s_cfg_valid;
static codec_cfg_t s_cfg;
static uint16_t s_conn_hdl;
static uint16_t s_mtu;

const char *bt_codec_name(bt_codec_t codec)
{
    switch (codec) {
    case BT_CODEC_SBC: return "sbc";
    case BT_CODEC_AAC: return "aac";
    case BT_CODEC_LHDC: return "lhdc";
    default: return "unknown";
    }
}

bool bt_codec_parse(const char *name, bt_codec_t *out)
{
    if (name == NULL || out == NULL) return false;
    if (strcasecmp(name, "sbc") == 0) { *out = BT_CODEC_SBC; return true; }
    if (strcasecmp(name, "aac") == 0) { *out = BT_CODEC_AAC; return true; }
    if (strcasecmp(name, "lhdc") == 0) { *out = BT_CODEC_LHDC; return true; }
    return false;
}

static void get_wanted(bt_codec_t *out)
{
    xSemaphoreTake(s_lock, portMAX_DELAY);
    *out = s_wanted;
    xSemaphoreGive(s_lock);
}

void a2dp_codec_set_wanted(bt_codec_t codec)
{
    if (codec < 0 || codec >= BT_CODEC_COUNT) return;
    bool changed = false;
    xSemaphoreTake(s_lock, portMAX_DELAY);
    changed = (s_wanted != codec);
    s_wanted = codec;
    xSemaphoreGive(s_lock);
    if (changed && s_task != NULL && s_vendor_ops_registered) {
        /* Must run while disconnected: SEID0 has the highest negotiation priority.
         * Before the first registration (boot/init) the caller registers SEPs. */
        esp_err_t er = a2dp_codec_register_seps();
        if (er != ESP_OK) ESP_LOGE(TAG, "SEP reorder for %s failed: %s", bt_codec_name(codec), esp_err_to_name(er));
    }
}

bt_codec_t a2dp_codec_get_wanted(void)
{
    bt_codec_t c;
    get_wanted(&c);
    return c;
}

static void fill_sbc_mcc(esp_a2d_mcc_t *m)
{
    memset(m, 0, sizeof(*m));
    m->type = ESP_A2D_MCT_SBC;
}

static int sbc_rate_from_cfg(uint8_t mask)
{
    if (mask & ESP_A2D_SBC_CIE_SF_44K) return 44100;
    if (mask & ESP_A2D_SBC_CIE_SF_48K) return 48000;
    return 0;
}

static int sbc_blocks_from_cfg(uint8_t mask)
{
    if (mask & ESP_A2D_SBC_CIE_BLOCK_LEN_16) return 16;
    if (mask & ESP_A2D_SBC_CIE_BLOCK_LEN_12) return 12;
    if (mask & ESP_A2D_SBC_CIE_BLOCK_LEN_8) return 8;
    if (mask & ESP_A2D_SBC_CIE_BLOCK_LEN_4) return 4;
    return 0;
}

static int sbc_subbands_from_cfg(uint8_t mask)
{
    if (mask & ESP_A2D_SBC_CIE_NUM_SUBBANDS_8) return 8;
    if (mask & ESP_A2D_SBC_CIE_NUM_SUBBANDS_4) return 4;
    return 0;
}

static int sbc_alloc_from_cfg(uint8_t mask, uint8_t *out)
{
    if (mask & ESP_A2D_SBC_CIE_ALLOC_MTHD_LOUDNESS) { *out = ESP_A2D_SBC_CIE_ALLOC_MTHD_LOUDNESS; return 0; }
    if (mask & ESP_A2D_SBC_CIE_ALLOC_MTHD_SNR) { *out = ESP_A2D_SBC_CIE_ALLOC_MTHD_SNR; return 0; }
    return -1;
}

static esp_err_t build_sbc_pref(const esp_a2d_cie_sbc_t *caps, esp_a2d_mcc_t *pref)
{
    if ((caps->samp_freq & ESP_A2D_SBC_CIE_SF_44K) == 0) return ESP_ERR_NOT_SUPPORTED;
    fill_sbc_mcc(pref);
    esp_a2d_cie_sbc_t *s = &pref->cie.sbc_info;
    s->samp_freq = ESP_A2D_SBC_CIE_SF_44K;
    if (caps->ch_mode & ESP_A2D_SBC_CIE_CH_MODE_JOINT_STEREO) s->ch_mode = ESP_A2D_SBC_CIE_CH_MODE_JOINT_STEREO;
    else if (caps->ch_mode & ESP_A2D_SBC_CIE_CH_MODE_STEREO) s->ch_mode = ESP_A2D_SBC_CIE_CH_MODE_STEREO;
    else return ESP_ERR_NOT_SUPPORTED;
    if (caps->block_len & ESP_A2D_SBC_CIE_BLOCK_LEN_16) s->block_len = ESP_A2D_SBC_CIE_BLOCK_LEN_16;
    else if (caps->block_len & ESP_A2D_SBC_CIE_BLOCK_LEN_12) s->block_len = ESP_A2D_SBC_CIE_BLOCK_LEN_12;
    else if (caps->block_len & ESP_A2D_SBC_CIE_BLOCK_LEN_8) s->block_len = ESP_A2D_SBC_CIE_BLOCK_LEN_8;
    else if (caps->block_len & ESP_A2D_SBC_CIE_BLOCK_LEN_4) s->block_len = ESP_A2D_SBC_CIE_BLOCK_LEN_4;
    else return ESP_ERR_NOT_SUPPORTED;
    if (caps->num_subbands & ESP_A2D_SBC_CIE_NUM_SUBBANDS_8) s->num_subbands = ESP_A2D_SBC_CIE_NUM_SUBBANDS_8;
    else if (caps->num_subbands & ESP_A2D_SBC_CIE_NUM_SUBBANDS_4) s->num_subbands = ESP_A2D_SBC_CIE_NUM_SUBBANDS_4;
    else return ESP_ERR_NOT_SUPPORTED;
    if (caps->alloc_mthd & ESP_A2D_SBC_CIE_ALLOC_MTHD_LOUDNESS) s->alloc_mthd = ESP_A2D_SBC_CIE_ALLOC_MTHD_LOUDNESS;
    else if (caps->alloc_mthd & ESP_A2D_SBC_CIE_ALLOC_MTHD_SNR) s->alloc_mthd = ESP_A2D_SBC_CIE_ALLOC_MTHD_SNR;
    else return ESP_ERR_NOT_SUPPORTED;
    uint8_t min_bp = caps->min_bitpool; if (min_bp < 2) min_bp = 2;
    uint8_t max_bp = caps->max_bitpool; if (max_bp > 53) max_bp = 53;
    if (max_bp < min_bp) return ESP_ERR_NOT_SUPPORTED;
    s->min_bitpool = min_bp;
    s->max_bitpool = max_bp;
    return ESP_OK;
}

static bool parse_sbc_cfg(const esp_a2d_cie_sbc_t *s, codec_cfg_t *out)
{
    int sr = sbc_rate_from_cfg(s->samp_freq);
    int blocks = sbc_blocks_from_cfg(s->block_len);
    int subbands = sbc_subbands_from_cfg(s->num_subbands);
    uint8_t alloc = 0;
    if (sr != 44100 || blocks == 0 || subbands == 0 || sbc_alloc_from_cfg(s->alloc_mthd, &alloc) != 0) return false;
    if ((s->ch_mode & (ESP_A2D_SBC_CIE_CH_MODE_JOINT_STEREO | ESP_A2D_SBC_CIE_CH_MODE_STEREO)) == 0) return false;
    if (s->ch_mode & ESP_A2D_SBC_CIE_CH_MODE_JOINT_STEREO) out->sbc_ch_mode = ESP_SBC_CH_MODE_JOINT_STEREO;
    else out->sbc_ch_mode = ESP_SBC_CH_MODE_STEREO;
    out->codec = BT_CODEC_SBC; out->sample_rate = 44100; out->channels = 2; out->bitrate = 0;
    out->frame_samples = (uint16_t)(blocks * subbands);
    out->sbc_blocks = (uint8_t)blocks; out->sbc_subbands = (uint8_t)subbands; out->sbc_alloc = alloc;
    out->sbc_bitpool = s->max_bitpool;
    return out->sbc_bitpool >= s->min_bitpool && out->sbc_bitpool >= 2;
}

static esp_err_t build_aac_pref(const esp_a2d_cie_m24_t *caps, esp_a2d_mcc_t *pref)
{
    if ((caps->samp_freq1 & ESP_A2D_M24_CIE_SF1_44K) == 0) return ESP_ERR_NOT_SUPPORTED;
    if ((caps->ch & ESP_A2D_M24_CIE_CH_2) == 0) return ESP_ERR_NOT_SUPPORTED;
    uint8_t lc = 0;
    if (caps->obj_type & ESP_A2D_M24_CIE_OBJ_TYPE_2_AAC_LC) lc = ESP_A2D_M24_CIE_OBJ_TYPE_2_AAC_LC;
    else if (caps->obj_type & ESP_A2D_M24_CIE_OBJ_TYPE_4_AAC_LC) lc = ESP_A2D_M24_CIE_OBJ_TYPE_4_AAC_LC;
    else return ESP_ERR_NOT_SUPPORTED;
    memset(pref, 0, sizeof(*pref));
    pref->type = ESP_A2D_MCT_M24;
    esp_a2d_cie_m24_t *m = &pref->cie.m24_info;
    m->drc = 0;
    m->obj_type = lc;
    m->samp_freq1 = ESP_A2D_M24_CIE_SF1_44K;
    m->samp_freq2 = 0;
    m->ch = ESP_A2D_M24_CIE_CH_2;
    m->vbr = 0;
    m->br1 = (uint8_t)((CODEC_AAC_BITRATE_DEFAULT >> 16) & ESP_A2D_M24_CIE_BR1_MSK);
    m->br2 = (uint8_t)((CODEC_AAC_BITRATE_DEFAULT >> 8) & ESP_A2D_M24_CIE_BR2_MSK);
    m->br3 = (uint8_t)(CODEC_AAC_BITRATE_DEFAULT & ESP_A2D_M24_CIE_BR3_MSK);
    return ESP_OK;
}

static uint32_t aac_bitrate_from_cfg(const esp_a2d_cie_m24_t *m)
{
    return ((uint32_t)(m->br1 & ESP_A2D_M24_CIE_BR1_MSK) << 16) |
           ((uint32_t)(m->br2 & ESP_A2D_M24_CIE_BR2_MSK) << 8) |
           (uint32_t)(m->br3 & ESP_A2D_M24_CIE_BR3_MSK);
}

static bool parse_aac_cfg(const esp_a2d_cie_m24_t *m, codec_cfg_t *out)
{
    if ((m->samp_freq1 & ESP_A2D_M24_CIE_SF1_44K) == 0) return false;
    if ((m->ch & ESP_A2D_M24_CIE_CH_2) == 0) return false;
    if ((m->obj_type & (ESP_A2D_M24_CIE_OBJ_TYPE_2_AAC_LC | ESP_A2D_M24_CIE_OBJ_TYPE_4_AAC_LC)) == 0) return false;
    uint32_t br = aac_bitrate_from_cfg(m);
    if (br == 0) br = CODEC_AAC_BITRATE_DEFAULT;
    if (br < 96000) br = 96000;
    if (br > 160000) br = 160000;
    out->codec = BT_CODEC_AAC; out->sample_rate = 44100; out->channels = 2; out->bitrate = br;
    out->frame_samples = 1024;
    return true;
}

static bool lhdc_is_ours(const esp_a2d_mcc_t *m)
{
    if (m == NULL || m->type != ESP_A2D_MCT_NON_A2DP) return false;
    const esp_a2d_cie_vendor_t *v = &m->cie.vendor_info;
    return v->value_len == 5 &&
           memcmp(v->vendor_id, LHDC_VENDOR_ID, sizeof(LHDC_VENDOR_ID)) == 0 &&
           memcmp(v->codec_id, LHDC_CODEC_ID, sizeof(LHDC_CODEC_ID)) == 0;
}

static void lhdc_fill_mcc(esp_a2d_mcc_t *m, uint8_t v0, uint8_t v1, uint8_t v2, uint8_t v3, uint8_t v4)
{
    memset(m, 0, sizeof(*m));
    m->type = ESP_A2D_MCT_NON_A2DP;
    esp_a2d_cie_vendor_t *v = &m->cie.vendor_info;
    memcpy(v->vendor_id, LHDC_VENDOR_ID, sizeof(LHDC_VENDOR_ID));
    memcpy(v->codec_id, LHDC_CODEC_ID, sizeof(LHDC_CODEC_ID));
    v->value_len = 5;
    v->value[0] = v0; v->value[1] = v1; v->value[2] = v2; v->value[3] = v3; v->value[4] = v4;
}

static esp_err_t build_lhdc_pref(esp_a2d_mcc_t *pref)
{
    /* 44.1 kHz, 16-bit, stereo, V1, 5 ms frames, 64..500 kbps, no optional features. */
    lhdc_fill_mcc(pref, LHDC_V_RATE_44100, LHDC_V_BIT16 | LHDC_V_MAX_500K | LHDC_V_MIN_64K,
                  LHDC_V_VER_1 | LHDC_V_FRAME_5MS, 0, 0);
    return ESP_OK;
}

static bool lhdc_cfg_in_caps(const esp_a2d_mcc_t *local_caps, const esp_a2d_mcc_t *cfg)
{
    if (!lhdc_is_ours(local_caps) || !lhdc_is_ours(cfg)) return false;
    const uint8_t *lc = local_caps->cie.vendor_info.value;
    const uint8_t *v = cfg->cie.vendor_info.value;
    if (v[0] != LHDC_V_RATE_44100 || (lc[0] & v[0]) == 0) return false;
    if ((v[1] & 0x07) != LHDC_V_BIT16 || (lc[1] & LHDC_V_BIT16) == 0) return false;
    if ((v[2] & 0x0f) != LHDC_V_VER_1 || (v[2] & LHDC_V_FRAME_5MS) == 0) return false;
    if ((lc[2] & LHDC_V_FRAME_5MS) == 0) return false;
    if (v[3] != 0 || v[4] != 0) return false;
    return true;
}

static bool lhdc_select_cfg(const esp_a2d_mcc_t *local_caps, const esp_a2d_mcc_t *peer_caps, esp_a2d_mcc_t *cfg)
{
    if (!lhdc_is_ours(local_caps) || !lhdc_is_ours(peer_caps)) return false;
    const uint8_t *p = peer_caps->cie.vendor_info.value;
    if ((p[0] & LHDC_V_RATE_44100) == 0) return false;
    if ((p[1] & LHDC_V_BIT16) == 0) return false;
    if ((p[2] & 0x0f) != LHDC_V_VER_1 || (p[2] & LHDC_V_FRAME_5MS) == 0) return false;
    /* Preserve the sink's declared bit-rate range bits; fixed stream is 400 kbps. */
    uint8_t v1 = LHDC_V_BIT16 | (p[1] & 0x30) | (p[1] & 0xc0);
    lhdc_fill_mcc(cfg, LHDC_V_RATE_44100, v1, LHDC_V_VER_1 | LHDC_V_FRAME_5MS, 0, 0);
    return lhdc_cfg_in_caps(local_caps, cfg);
}

static const esp_a2d_vendor_codec_ops_t s_lhdc_ops = {
    .select_cfg = lhdc_select_cfg,
    .cfg_in_caps = lhdc_cfg_in_caps,
    .no_rtp_hdr = NULL,
};

static bool parse_lhdc_cfg(const esp_a2d_mcc_t *m, codec_cfg_t *out)
{
    if (!lhdc_is_ours(m)) return false;
    const uint8_t *v = m->cie.vendor_info.value;
    if (v[0] != LHDC_V_RATE_44100 || (v[1] & 0x07) != LHDC_V_BIT16) return false;
    if ((v[2] & 0x0f) != LHDC_V_VER_1 || (v[2] & LHDC_V_FRAME_5MS) == 0) return false;
    if (v[3] != 0 || v[4] != 0) return false;
    out->codec = BT_CODEC_LHDC; out->sample_rate = 44100; out->channels = 2; out->bitrate = CODEC_LHDC_BITRATE;
    out->frame_samples = CODEC_LHDC_FRAME_SAMPLES;
    return true;
}

esp_err_t a2dp_codec_build_pref(const esp_a2d_mcc_t *caps, esp_a2d_mcc_t *pref)
{
    if (caps == NULL || pref == NULL) return ESP_ERR_INVALID_ARG;
    bt_codec_t wanted;
    get_wanted(&wanted);
    if (wanted == BT_CODEC_SBC) {
        if (caps->type != ESP_A2D_MCT_SBC) return ESP_ERR_NOT_FOUND;
        return build_sbc_pref(&caps->cie.sbc_info, pref);
    }
    if (wanted == BT_CODEC_AAC) {
        if (caps->type != ESP_A2D_MCT_M24) return ESP_ERR_NOT_FOUND;
        return build_aac_pref(&caps->cie.m24_info, pref);
    }
    if (wanted == BT_CODEC_LHDC) {
        if (caps->type != ESP_A2D_MCT_NON_A2DP) return ESP_ERR_NOT_FOUND;
        if (!lhdc_is_ours(caps)) return ESP_ERR_NOT_FOUND; /* e.g. another vendor codec */
        return build_lhdc_pref(pref);
    }
    return ESP_ERR_NOT_SUPPORTED;
}

void a2dp_codec_clear_cfg(void)
{
    xSemaphoreTake(s_lock, portMAX_DELAY);
    s_cfg_valid = false;
    memset(&s_cfg, 0, sizeof(s_cfg));
    xSemaphoreGive(s_lock);
}

bool a2dp_codec_accept_cfg(const esp_a2d_mcc_t *mcc)
{
    if (mcc == NULL) return false;
    bt_codec_t wanted; get_wanted(&wanted);
    codec_cfg_t c; memset(&c, 0, sizeof(c));
    bool ok = false;
    if (wanted == BT_CODEC_SBC && mcc->type == ESP_A2D_MCT_SBC) ok = parse_sbc_cfg(&mcc->cie.sbc_info, &c);
    else if (wanted == BT_CODEC_AAC && mcc->type == ESP_A2D_MCT_M24) ok = parse_aac_cfg(&mcc->cie.m24_info, &c);
    else if (wanted == BT_CODEC_LHDC && mcc->type == ESP_A2D_MCT_NON_A2DP) ok = parse_lhdc_cfg(mcc, &c);
    if (!ok) return false;
    xSemaphoreTake(s_lock, portMAX_DELAY);
    if (s_wanted != wanted) { xSemaphoreGive(s_lock); return false; }
    s_cfg = c; s_cfg_valid = true;
    xSemaphoreGive(s_lock);
    ESP_LOGI(TAG, "negotiated codec=%s rate=%" PRIu32 " ch=%u bitrate=%" PRIu32 " frame_samples=%u bitpool=%u",
             bt_codec_name(c.codec), c.sample_rate, (unsigned)c.channels, c.bitrate,
             (unsigned)c.frame_samples, (unsigned)c.sbc_bitpool);
    return true;
}

void a2dp_codec_on_connected(uint16_t conn_hdl, uint16_t mtu)
{
    xSemaphoreTake(s_lock, portMAX_DELAY);
    s_conn_hdl = conn_hdl; s_mtu = mtu;
    xSemaphoreGive(s_lock);
    ESP_LOGI(TAG, "link ready: hdl=%u audio_mtu=%u wanted=%s", conn_hdl, mtu, bt_codec_name(a2dp_codec_get_wanted()));
}

void a2dp_codec_on_disconnected(void)
{
    xSemaphoreTake(s_lock, portMAX_DELAY);
    s_conn_hdl = 0; s_mtu = 0; s_cfg_valid = false; memset(&s_cfg, 0, sizeof(s_cfg));
    xSemaphoreGive(s_lock);
}

typedef struct {
    codec_cfg_t cfg;
    uint16_t conn_hdl;
    uint16_t mtu;
    esp_audio_enc_handle_t enc;
    lhdcv5_enc_t *lhdc;
    void *lhdc_mem;
    int in_bytes;
    int out_bytes;
    uint8_t *in_buf;
    uint8_t *out_buf;
    uint8_t *packet_buf;
    uint8_t lhdc_seq;
    bool static_bufs;   /* in_buf/out_buf point to static internal arrays (not heap) */
} encoder_t;

static void close_encoder(encoder_t *e)
{
    if (e->enc != NULL) { (void)esp_audio_enc_close(e->enc); e->enc = NULL; }
    if (!e->static_bufs) {
        if (e->in_buf != NULL) heap_caps_free(e->in_buf);
        if (e->out_buf != NULL) heap_caps_free(e->out_buf);
    }
    if (e->packet_buf != NULL) heap_caps_free(e->packet_buf);
    if (e->lhdc_mem != NULL) heap_caps_free(e->lhdc_mem);
    e->in_buf = e->out_buf = e->packet_buf = NULL; e->lhdc_mem = NULL; e->lhdc = NULL; e->static_bufs = false;
}

static esp_err_t open_encoder(encoder_t *e, const codec_cfg_t *cfg, uint16_t conn_hdl, uint16_t mtu)
{
    memset(e, 0, sizeof(*e));
    e->cfg = *cfg; e->conn_hdl = conn_hdl; e->mtu = mtu;
    if (cfg->codec == BT_CODEC_SBC || cfg->codec == BT_CODEC_AAC) {
        esp_audio_enc_config_t ecfg; memset(&ecfg, 0, sizeof(ecfg));
        esp_sbc_enc_config_t sc; memset(&sc, 0, sizeof(sc)); /* must stay alive through esp_audio_enc_open below */
        if (cfg->codec == BT_CODEC_SBC) {
            sc.sbc_mode = ESP_SBC_MODE_STD; sc.bits_per_sample = 16; sc.sample_rate = cfg->sample_rate;
            sc.ch_mode = (esp_sbc_ch_mode_t)cfg->sbc_ch_mode;
            sc.block_length = cfg->sbc_blocks; sc.sub_bands_num = cfg->sbc_subbands;
            sc.allocation_method = (esp_sbc_allocation_method_t)(cfg->sbc_alloc == ESP_A2D_SBC_CIE_ALLOC_MTHD_SNR ? ESP_SBC_ALLOC_SNR : ESP_SBC_ALLOC_LOUDNESS);
            sc.bitpool = (uint16_t)cfg->sbc_bitpool;
            ecfg.type = ESP_AUDIO_TYPE_SBC; ecfg.cfg = &sc; ecfg.cfg_sz = sizeof(sc);
        } else {
            static esp_aac_enc_config_t ac;
            memset(&ac, 0, sizeof(ac));
            ac.sample_rate = (int)cfg->sample_rate; ac.channel = ESP_AUDIO_DUAL; ac.bits_per_sample = ESP_AUDIO_BIT16;
            ac.bitrate = (int)cfg->bitrate; ac.adts_used = false;
            ecfg.type = ESP_AUDIO_TYPE_AAC; ecfg.cfg = &ac; ecfg.cfg_sz = sizeof(ac);
        }
        /* The S31 ASM AAC encoder faults when its internal state lives in PSRAM
         * (verified: Load access fault in POST_LONG_WINDOW_MDCT_P4_ASM with a
         * 0x2e00xxxx operand). Its context is allocated with calloc() through
         * media_lib, so temporarily raise the malloc->internal preference
         * threshold while opening the encoder, then restore the default. */
        const size_t aac_internal_limit = 512U * 1024U;
        bool raised_internal = false;
        if (cfg->codec == BT_CODEC_AAC) {
            heap_caps_malloc_extmem_enable(aac_internal_limit);
            raised_internal = true;
        }
        esp_audio_err_t ar = esp_audio_enc_open(&ecfg, &e->enc);
        if (raised_internal) {
#ifdef CONFIG_SPIRAM_MALLOC_ALWAYSINTERNAL
            heap_caps_malloc_extmem_enable((size_t)CONFIG_SPIRAM_MALLOC_ALWAYSINTERNAL);
#else
            heap_caps_malloc_extmem_enable(16384);
#endif
        }
        if (ar != ESP_AUDIO_ERR_OK || e->enc == NULL) { atomic_store(&s_open_error, 1000 + (int)ar); ESP_LOGE(TAG, "esp_audio_enc_open(%s) failed: %d", bt_codec_name(cfg->codec), (int)ar); close_encoder(e); return ESP_FAIL; }
        int in_sz = 0, out_sz = 0;
        ar = esp_audio_enc_get_frame_size(e->enc, &in_sz, &out_sz);
        if (ar != ESP_AUDIO_ERR_OK || in_sz <= 0 || out_sz <= 0 || out_sz > (int)CODEC_TX_PACKET_MAX) { atomic_store(&s_open_error, 1100 + (int)ar); ESP_LOGE(TAG, "frame_size failed: %d in=%d out=%d", (int)ar, in_sz, out_sz); close_encoder(e); return ESP_FAIL; }
        if (in_sz % 4 != 0) { atomic_store(&s_open_error, 1200 + in_sz); ESP_LOGE(TAG, "invalid PCM frame size %d", in_sz); close_encoder(e); return ESP_FAIL; }
        e->in_bytes = in_sz; e->out_bytes = out_sz; e->cfg.frame_samples = (uint16_t)(in_sz / 4);
        atomic_store(&s_enc_in_sz, in_sz); atomic_store(&s_enc_out_sz, out_sz);
        /* Encoder input/output buffers MUST be in internal RAM, 32-byte aligned:
         * the ESP32-S31 assembly-optimized AAC encoder faults when given PSRAM
         * pointers (verified: Load access fault in POST_LONG_WINDOW_MDCT_P4_ASM
         * with a 0x2e00xxxx operand). These frames are small (~5-8 KB total). */
        /* The ASM AAC encoder needs its PCM/output buffers in internal RAM
         * (PSRAM pointers faulted in POST_LONG_WINDOW_MDCT_P4_ASM). After the
         * encoder context is opened, internal heap can be too fragmented for a
         * fresh 4 KB block, so use static 64-byte aligned buffers for AAC/SBC
         * (max in 8192 + out 4096 bytes; single encoder instance at a time). */
        static uint8_t s_in_buf[4096] __attribute__((aligned(64)));
        static uint8_t s_out_buf[2048] __attribute__((aligned(64)));
        if ((size_t)in_sz > sizeof(s_in_buf) || (size_t)out_sz + 64U > sizeof(s_out_buf)) {
            atomic_store(&s_open_error, 1350); close_encoder(e); return ESP_ERR_INVALID_SIZE;
        }
        e->in_buf = s_in_buf;
        e->out_buf = s_out_buf;
        e->static_bufs = true;
        e->packet_buf = heap_caps_malloc(CODEC_TX_PACKET_MAX, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
        if (e->in_buf == NULL || e->out_buf == NULL || e->packet_buf == NULL) { atomic_store(&s_open_error, 1300); ESP_LOGE(TAG, "encoder buffers alloc failed in=%d out=%d (in_buf=%p out_buf=%p)", in_sz, out_sz, e->in_buf, e->out_buf); close_encoder(e); return ESP_ERR_NO_MEM; }
        ESP_LOGI(TAG, "%s encoder open: in=%d out=%d frame=%u samples", bt_codec_name(cfg->codec), in_sz, out_sz, (unsigned)e->cfg.frame_samples);
        return ESP_OK;
    }
    if (cfg->codec == BT_CODEC_LHDC) {
        size_t ctx_size = lhdcv5_enc_context_size();
        e->lhdc_mem = heap_caps_aligned_alloc(8, ctx_size, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
        if (e->lhdc_mem == NULL) { atomic_store(&s_open_error, 1400); ESP_LOGE(TAG, "LHDC context alloc failed (%u bytes)", (unsigned)ctx_size); close_encoder(e); return ESP_ERR_NO_MEM; }
        e->lhdc = lhdcv5_enc_setup_mem(e->lhdc_mem, LHDC_VERSION_1);
        if (e->lhdc == NULL) { atomic_store(&s_open_error, 1401); ESP_LOGE(TAG, "lhdcv5_enc_setup_mem failed"); close_encoder(e); return ESP_FAIL; }
        uint32_t transport_mtu = mtu > 12 ? (uint32_t)mtu - 12U : (uint32_t)mtu;
        if (transport_mtu < LHDC_MTU_MIN) transport_mtu = LHDC_MTU_MIN;
        if (transport_mtu > LHDC_MTU_MAX) transport_mtu = LHDC_MTU_MAX;
        int32_t lr = lhdcv5_enc_init_encoder(e->lhdc, 44100, 16, CODEC_LHDC_QUALITY, transport_mtu, LHDC_ENC_INTERVAL_10MS);
        if (lr != LHDC_FRET_SUCCESS) { atomic_store(&s_open_error, 1500 + lr); ESP_LOGE(TAG, "lhdcv5_enc_init_encoder failed: %" PRId32 " (mtu=%" PRIu32 ")", lr, transport_mtu); close_encoder(e); return ESP_FAIL; }
        uint32_t block = 0; (void)lhdcv5_enc_get_block_size(e->lhdc, &block);
        if (block != CODEC_LHDC_FRAME_SAMPLES) { ESP_LOGE(TAG, "unexpected LHDC block size %" PRIu32, block); close_encoder(e); return ESP_FAIL; }
        e->cfg.frame_samples = (uint16_t)block;
        e->in_bytes = (int)(block * 2U * 2U); e->out_bytes = (int)CODEC_TX_PACKET_MAX - 2;
        e->in_buf = heap_caps_malloc((size_t)e->in_bytes, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
        e->out_buf = heap_caps_malloc((size_t)e->out_bytes + 2U, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
        if (e->in_buf == NULL || e->out_buf == NULL) { ESP_LOGE(TAG, "LHDC buffers alloc failed"); close_encoder(e); return ESP_ERR_NO_MEM; }
        ESP_LOGI(TAG, "LHDC encoder open: block=%" PRIu32 " samples, transport_mtu=%" PRIu32 ", quality=%" PRIu32 ", interval=10ms", block, transport_mtu, (uint32_t)CODEC_LHDC_QUALITY);
        return ESP_OK;
    }
    return ESP_ERR_NOT_SUPPORTED;
}

static bool read_pcm_or_silence(encoder_t *e, uint8_t *dst, int len)
{
    /* Pause / seek keep-alive: keep the stream in STREAMING and the encoder
     * pacing, but do NOT touch the PCM ring (the playback position must stay
     * frozen and stale ring data must never reach the sink). */
    if (audio_player_tx_should_silence()) {
        memset(dst, 0, (size_t)len);
        atomic_fetch_add(&s_bytes_supplied, (unsigned)len);
        return atomic_load(&s_stream_on);
    }
    int off = 0; bool in_gap = false; int64_t gap_start = 0;
    while (off < len) {
        if (!atomic_load(&s_stream_on)) return false;
        size_t got = audio_player_pcm_read(dst + off, (size_t)(len - off), 5);
        if (got > 0) { off += (int)got; in_gap = false; continue; }
        if (!in_gap) { in_gap = true; gap_start = esp_timer_get_time(); atomic_fetch_add(&s_underruns, 1); }
        /* Short track-switch/decode gaps wait for fresh PCM instead of padding
         * silence immediately (silence padding desyncs headset buffers). */
        if (esp_timer_get_time() - gap_start > 300000) {
            memset(dst + off, 0, (size_t)(len - off)); off = len; break;
        }
        vTaskDelay(1);
    }
    atomic_fetch_add(&s_bytes_supplied, (unsigned)len);
    (void)e;
    return atomic_load(&s_stream_on);
}

static esp_err_t send_payload(encoder_t *e, uint8_t *data, uint16_t len, uint32_t *rtp_ts, uint32_t samples, uint16_t frames)
{
    if (len == 0) return ESP_ERR_INVALID_ARG;
    esp_a2d_audio_buff_t *b = esp_a2d_audio_buff_alloc(len);
    if (b == NULL) { atomic_fetch_add(&s_send_errors, 1); return ESP_ERR_NO_MEM; }
    memcpy(b->data, data, len);
    b->data_len = len; b->number_frame = frames; b->timestamp = *rtp_ts;
    esp_err_t err = ESP_FAIL;
    for (int tries = 0; tries < 10; tries++) {
        err = esp_a2d_source_audio_data_send(e->conn_hdl, b);
        if (err == ESP_OK) { *rtp_ts += samples; atomic_fetch_add(&s_packets_sent, 1); return ESP_OK; }
        if (err == ESP_ERR_INVALID_STATE || !atomic_load(&s_stream_on)) { esp_a2d_audio_buff_free(b); return ESP_ERR_INVALID_STATE; }
        if (err != ESP_FAIL) break;
        vTaskDelay(pdMS_TO_TICKS(5));
    }
    atomic_fetch_add(&s_send_errors, 1);
    ESP_LOGW(TAG, "send failed len=%u err=%s tries exhausted", (unsigned)len, esp_err_to_name(err));
    esp_a2d_audio_buff_free(b);
    return err;
}

static void pace_packet(int64_t *next_us, uint32_t samples)
{
    /* A2DP packets must be paced against the audio clock, not the RTOS tick.
     * vTaskDelay at 100 Hz used to lose up to a tick per frame (AAC ended up at
     * 0.98x real time, slowly draining the sink buffer). With CONFIG_FREERTOS_HZ
     * = 1000 sleep almost the whole gap, then spin the last < 1.5 ms so every
     * RTP timestamp is hit exactly. */
    int64_t now = esp_timer_get_time();
    *next_us += (int64_t)((uint64_t)samples * 1000000ULL / APP_PLAYBACK_HZ);
    if (*next_us < now) *next_us = now;
    int64_t remain = *next_us - now;
    if (remain > 1500) {
        TickType_t ticks = pdMS_TO_TICKS((uint32_t)((remain - 800) / 1000));
        if (ticks > 0) vTaskDelay(ticks);
    }
    while (esp_timer_get_time() < *next_us) { }
}

static void run_encoder_stream(encoder_t *e)
{
    atomic_store(&s_debug_stage, 40);
    uint32_t rtp_ts = 0;
    int64_t next_us = esp_timer_get_time();
    if (e->cfg.codec == BT_CODEC_SBC) {
        uint32_t usable = e->mtu > CODEC_MTU_OVERHEAD ? (uint32_t)e->mtu - CODEC_MTU_OVERHEAD : e->mtu;
        uint32_t max_frames = usable / (uint32_t)e->out_bytes; if (max_frames < 1) max_frames = 1;
        uint32_t target = (APP_PLAYBACK_HZ * 20U / 1000U + e->cfg.frame_samples - 1U) / e->cfg.frame_samples;
        if (target < 1) target = 1;
        if (target > max_frames) target = max_frames;
        if (target > 15) target = 15;
        while (atomic_load(&s_stream_on)) {
            size_t total = 0; uint32_t n = 0;
            for (uint32_t i = 0; i < target; i++) {
                if (!read_pcm_or_silence(e, e->in_buf, e->in_bytes)) return;
                atomic_store(&s_debug_stage, 50);
                esp_audio_enc_in_frame_t inf = { .buffer = e->in_buf, .len = (uint32_t)e->in_bytes };
                esp_audio_enc_out_frame_t outf; memset(&outf, 0, sizeof(outf));
                outf.buffer = e->out_buf; outf.len = (uint32_t)e->out_bytes + 64U;
                esp_audio_err_t ar = esp_audio_enc_process(e->enc, &inf, &outf);
                if (ar != ESP_AUDIO_ERR_OK || outf.encoded_bytes == 0 || total + outf.encoded_bytes > CODEC_TX_PACKET_MAX) {
                    ESP_LOGE(TAG, "SBC encode failed: %d bytes=%" PRIu32, (int)ar, outf.encoded_bytes);
                    atomic_fetch_add(&s_send_errors, 1); atomic_store(&s_stream_on, false); return;
                }
                memcpy(e->packet_buf + total, e->out_buf, outf.encoded_bytes); total += outf.encoded_bytes; n++;
            }
            if (total > e->mtu) { ESP_LOGW(TAG, "SBC packet %u > mtu %u, dropped", (unsigned)total, e->mtu); atomic_fetch_add(&s_send_errors, 1); continue; }
            esp_err_t sr = send_payload(e, e->packet_buf, (uint16_t)total, &rtp_ts, n * e->cfg.frame_samples, (uint16_t)n);
            if (sr == ESP_ERR_INVALID_STATE) return;
            if (sr == ESP_OK) pace_packet(&next_us, n * e->cfg.frame_samples);
        }
        return;
    }
    if (e->cfg.codec == BT_CODEC_AAC) {
        while (atomic_load(&s_stream_on)) {
            if (!read_pcm_or_silence(e, e->in_buf, e->in_bytes)) return;
            atomic_store(&s_tx_core, (int)xPortGetCoreID());
            esp_audio_enc_in_frame_t inf = { .buffer = e->in_buf, .len = (uint32_t)e->in_bytes };
            esp_audio_enc_out_frame_t outf; memset(&outf, 0, sizeof(outf));
            outf.buffer = e->out_buf; outf.len = (uint32_t)e->out_bytes + 64U;
            int64_t enc_t0 = esp_timer_get_time();
            esp_audio_err_t ar = esp_audio_enc_process(e->enc, &inf, &outf);
            uint64_t enc_us = (uint64_t)(esp_timer_get_time() - enc_t0);
            atomic_fetch_add(&s_enc_us_sum, enc_us);
            atomic_fetch_add(&s_enc_us_count, 1);
            uint64_t prev_max = atomic_load(&s_enc_us_max);
            while (enc_us > prev_max && !atomic_compare_exchange_weak(&s_enc_us_max, &prev_max, enc_us)) {}
            if (ar != ESP_AUDIO_ERR_OK || outf.encoded_bytes == 0) { ESP_LOGE(TAG, "AAC encode failed: %d bytes=%" PRIu32, (int)ar, outf.encoded_bytes); atomic_fetch_add(&s_send_errors, 1); atomic_store(&s_stream_on, false); return; }
            if (outf.encoded_bytes + 20U > e->mtu) { ESP_LOGW(TAG, "AAC frame %" PRIu32 " exceeds mtu %u", outf.encoded_bytes, e->mtu); atomic_fetch_add(&s_send_errors, 1); continue; }
            int64_t send_t0 = esp_timer_get_time();
            esp_err_t sr = send_payload(e, e->out_buf, (uint16_t)outf.encoded_bytes, &rtp_ts, e->cfg.frame_samples, 1);
            uint64_t send_us = (uint64_t)(esp_timer_get_time() - send_t0);
            atomic_fetch_add(&s_send_us_sum, send_us);
            atomic_fetch_add(&s_send_us_count, 1);
            uint64_t send_prev_max = atomic_load(&s_send_us_max);
            while (send_us > send_prev_max && !atomic_compare_exchange_weak(&s_send_us_max, &send_prev_max, send_us)) {}
            if (sr == ESP_ERR_INVALID_STATE) return;
            if (sr == ESP_OK) pace_packet(&next_us, e->cfg.frame_samples);
        }
        return;
    }
    if (e->cfg.codec == BT_CODEC_LHDC) {
        while (atomic_load(&s_stream_on)) {
            if (!read_pcm_or_silence(e, e->in_buf, e->in_bytes)) return;
            uint32_t written = 0, frames = 0;
            uint8_t *raw = e->out_buf + 2;
            int32_t lr = lhdcv5_enc_encode(e->lhdc, e->in_buf, (size_t)e->in_bytes, raw, (size_t)e->out_bytes, &written, &frames);
            if (lr != LHDC_FRET_SUCCESS) { ESP_LOGE(TAG, "LHDC encode failed: %" PRId32 " written=%" PRIu32 " frames=%" PRIu32, lr, written, frames); atomic_fetch_add(&s_send_errors, 1); atomic_store(&s_stream_on, false); return; }
            if (written == 0) continue;
            if (frames == 0) frames = 1;
            uint32_t total = written + 2U;
            if (total > (uint32_t)e->mtu + 1U || frames > 63U) { ESP_LOGW(TAG, "LHDC packet too large: %" PRIu32 " bytes, %" PRIu32 " frames, mtu %u", total, frames, e->mtu); atomic_fetch_add(&s_send_errors, 1); e->lhdc_seq++; continue; }
            /* LHDC V5 media header (BlueALSA rtp_lhdc_media_header_t): two octets,
             * byte0 = latency:2 (low bits) | frame_count:6 (high bits), byte1 = seq_number.
             * Bluedroid prepends the 12-octet RTP header; the encoder supplies the frames. */
            e->out_buf[0] = (uint8_t)(((frames & 0x3FU) << 2) | 0x00U);
            e->out_buf[1] = e->lhdc_seq++;
            esp_err_t sr = send_payload(e, e->out_buf, (uint16_t)total, &rtp_ts, frames * e->cfg.frame_samples, (uint16_t)frames);
            if (sr == ESP_ERR_INVALID_STATE) return;
            if (sr == ESP_OK) pace_packet(&next_us, frames * e->cfg.frame_samples);
        }
        return;
    }
}

static void a2dp_tx_task(void *arg)
{
    (void)arg;
    for (;;) {
        ulTaskNotifyTake(pdTRUE, portMAX_DELAY);
        atomic_store(&s_debug_stage, 10);
        if (!atomic_load(&s_stream_on)) { xSemaphoreGive(s_idle_sem); continue; }
        codec_cfg_t cfg; uint16_t hdl = 0, mtu = 0; bool valid = false;
        xSemaphoreTake(s_lock, portMAX_DELAY);
        valid = s_cfg_valid && s_wanted == s_cfg.codec && s_conn_hdl != 0 && s_mtu > 0;
        if (valid) { cfg = s_cfg; hdl = s_conn_hdl; mtu = s_mtu; }
        xSemaphoreGive(s_lock);
        if (!valid) { atomic_store(&s_debug_stage, -1); atomic_store(&s_stream_on, false); xSemaphoreGive(s_idle_sem); continue; }
        atomic_store(&s_debug_stage, 20);
        encoder_t e; esp_err_t er = open_encoder(&e, &cfg, hdl, mtu);
        if (er != ESP_OK) { atomic_store(&s_debug_stage, -2); atomic_fetch_add(&s_send_errors, 1); atomic_store(&s_stream_on, false); xSemaphoreGive(s_idle_sem); continue; }
        atomic_store(&s_debug_stage, 30);
        run_encoder_stream(&e);
        atomic_store(&s_debug_stage, 90);
        atomic_store(&s_stream_on, false);
        close_encoder(&e);
        xSemaphoreGive(s_idle_sem);
    }
}

esp_err_t a2dp_codec_init(void)
{
    s_lock = xSemaphoreCreateMutex();
    s_idle_sem = xSemaphoreCreateBinary();
    if (s_lock == NULL || s_idle_sem == NULL) return ESP_ERR_NO_MEM;
    esp_audio_err_t ar = esp_sbc_enc_register();
    if (ar != ESP_AUDIO_ERR_OK) { ESP_LOGE(TAG, "esp_sbc_enc_register failed: %d", (int)ar); return ESP_FAIL; }
    ar = esp_aac_enc_register();
    if (ar != ESP_AUDIO_ERR_OK) { ESP_LOGE(TAG, "esp_aac_enc_register failed: %d", (int)ar); return ESP_FAIL; }
    /* Pins to core 1: the ESP32-S31 PIE coprocessor (used by the assembly AAC
     * codec) exists only on core 1. Keeping the encoder on core 1 also avoids
     * competing with the LVGL renderer, which is pinned to core 0. */
    if (xTaskCreatePinnedToCore(a2dp_tx_task, "a2dp_tx", APP_A2DP_TX_TASK_STACK, NULL, APP_A2DP_TX_TASK_PRIO, &s_task, 1) != pdPASS) return ESP_ERR_NO_MEM;
    atomic_store(&s_stream_on, false);
    ESP_LOGI(TAG, "external codec registry ready (SBC, AAC, LHDC-V5)");
    return ESP_OK;
}

esp_err_t a2dp_codec_register_seps(void)
{
    esp_err_t ret = ESP_OK;
    if (!s_vendor_ops_registered) {
        ret = esp_a2d_source_register_vendor_codec_ops(&s_lhdc_ops);
        if (ret != ESP_OK) { ESP_LOGE(TAG, "register vendor ops failed: %s", esp_err_to_name(ret)); return ret; }
        s_vendor_ops_registered = true;
    }
    esp_a2d_mcc_t sbc; fill_sbc_mcc(&sbc);
    sbc.cie.sbc_info.samp_freq = ESP_A2D_SBC_CIE_SF_44K | ESP_A2D_SBC_CIE_SF_48K;
    sbc.cie.sbc_info.ch_mode = ESP_A2D_SBC_CIE_CH_MODE_MONO | ESP_A2D_SBC_CIE_CH_MODE_DUAL_CHANNEL | ESP_A2D_SBC_CIE_CH_MODE_STEREO | ESP_A2D_SBC_CIE_CH_MODE_JOINT_STEREO;
    sbc.cie.sbc_info.block_len = ESP_A2D_SBC_CIE_BLOCK_LEN_4 | ESP_A2D_SBC_CIE_BLOCK_LEN_8 | ESP_A2D_SBC_CIE_BLOCK_LEN_12 | ESP_A2D_SBC_CIE_BLOCK_LEN_16;
    sbc.cie.sbc_info.num_subbands = ESP_A2D_SBC_CIE_NUM_SUBBANDS_4 | ESP_A2D_SBC_CIE_NUM_SUBBANDS_8;
    sbc.cie.sbc_info.alloc_mthd = ESP_A2D_SBC_CIE_ALLOC_MTHD_SNR | ESP_A2D_SBC_CIE_ALLOC_MTHD_LOUDNESS;
    sbc.cie.sbc_info.max_bitpool = 250; sbc.cie.sbc_info.min_bitpool = 2;
    esp_a2d_mcc_t aac; memset(&aac, 0, sizeof(aac)); aac.type = ESP_A2D_MCT_M24;
    aac.cie.m24_info.drc = ESP_A2D_M24_CIE_DRC_NS;
    aac.cie.m24_info.obj_type = ESP_A2D_M24_CIE_OBJ_TYPE_2_AAC_LC | ESP_A2D_M24_CIE_OBJ_TYPE_4_AAC_LC;
    aac.cie.m24_info.samp_freq1 = ESP_A2D_M24_CIE_SF1_44K;
    aac.cie.m24_info.ch = ESP_A2D_M24_CIE_CH_1 | ESP_A2D_M24_CIE_CH_2;
    aac.cie.m24_info.vbr = 0;
    aac.cie.m24_info.br1 = (uint8_t)((CODEC_AAC_BITRATE_DEFAULT >> 16) & ESP_A2D_M24_CIE_BR1_MSK);
    aac.cie.m24_info.br2 = (uint8_t)((CODEC_AAC_BITRATE_DEFAULT >> 8) & ESP_A2D_M24_CIE_BR2_MSK);
    aac.cie.m24_info.br3 = (uint8_t)(CODEC_AAC_BITRATE_DEFAULT & ESP_A2D_M24_CIE_BR3_MSK);
    esp_a2d_mcc_t lhdc; (void)build_lhdc_pref(&lhdc);
    bt_codec_t wanted; get_wanted(&wanted);
    /* Final layout: wanted codec at SEID0 (highest priority), SBC at SEID1 if wanted != SBC,
     * remaining codec at SEID2. Registration order is chosen so an SBC SEP always exists:
     * writing a non-SBC SEP over the last SBC one is rejected with ESP_A2D_SEP_REG_SBC_REQUIRED. */
    const esp_a2d_mcc_t *mccs[3];
    const char *names[3];
    uint8_t seids[3];
    if (wanted == BT_CODEC_AAC) {
        seids[0] = 1; mccs[0] = &sbc; names[0] = "sbc";
        seids[1] = 0; mccs[1] = &aac; names[1] = "aac";
        seids[2] = 2; mccs[2] = &lhdc; names[2] = "lhdc";
    } else if (wanted == BT_CODEC_LHDC) {
        seids[0] = 1; mccs[0] = &sbc; names[0] = "sbc";
        seids[1] = 0; mccs[1] = &lhdc; names[1] = "lhdc";
        seids[2] = 2; mccs[2] = &aac; names[2] = "aac";
    } else {
        seids[0] = 0; mccs[0] = &sbc; names[0] = "sbc";
        seids[1] = 1; mccs[1] = &aac; names[1] = "aac";
        seids[2] = 2; mccs[2] = &lhdc; names[2] = "lhdc";
    }
    for (uint8_t i = 0; i < 3; i++) {
        ret = esp_a2d_source_register_stream_endpoint(seids[i], mccs[i]);
        if (ret != ESP_OK) { ESP_LOGE(TAG, "SEP %u (%s) register failed: %s", seids[i], names[i], esp_err_to_name(ret)); return ret; }
    }
    ESP_LOGI(TAG, "A2DP source SEPs registered: wanted=%s; registration order %s@%u, %s@%u, %s@%u",
             bt_codec_name(wanted), names[0], seids[0], names[1], seids[1], names[2], seids[2]);
    return ESP_OK;
}

void a2dp_codec_stream_start(void)
{
    if (s_task == NULL) return;
    bool valid = false;
    xSemaphoreTake(s_lock, portMAX_DELAY); valid = s_cfg_valid; xSemaphoreGive(s_lock);
    if (!valid) { ESP_LOGW(TAG, "stream start ignored: no negotiated codec config"); return; }
    if (atomic_exchange(&s_stream_on, true)) return;
    (void)xSemaphoreTake(s_idle_sem, 0);
    xTaskNotifyGive(s_task);
}

void a2dp_codec_stream_stop(void)
{
    if (s_task == NULL) return;
    if (!atomic_exchange(&s_stream_on, false)) return;
    xTaskNotifyGive(s_task);
    if (xSemaphoreTake(s_idle_sem, pdMS_TO_TICKS(1500)) != pdTRUE) { ESP_LOGW(TAG, "encoder stop timeout"); }
}

void a2dp_codec_get_status(a2dp_codec_status_t *out)
{
    if (out == NULL) return;
    memset(out, 0, sizeof(*out));
    out->bytes_supplied = atomic_load(&s_bytes_supplied);
    out->underruns = atomic_load(&s_underruns);
    out->packets_sent = atomic_load(&s_packets_sent);
    out->send_errors = atomic_load(&s_send_errors);
    out->debug_stage = atomic_load(&s_debug_stage);
    out->open_error = atomic_load(&s_open_error);
    out->enc_in_sz = atomic_load(&s_enc_in_sz);
    out->enc_out_sz = atomic_load(&s_enc_out_sz);
    uint32_t ec = atomic_load(&s_enc_us_count);
    out->enc_us_avg = ec ? (uint32_t)(atomic_load(&s_enc_us_sum) / ec) : 0;
    out->enc_us_max = (uint32_t)atomic_load(&s_enc_us_max);
    out->tx_core = atomic_load(&s_tx_core);
    uint32_t sc = atomic_load(&s_send_us_count);
    out->send_us_avg = sc ? (uint32_t)(atomic_load(&s_send_us_sum) / sc) : 0;
    out->send_us_max = (uint32_t)atomic_load(&s_send_us_max);
    out->enc_frames = ec;
    if (s_lock != NULL) {
        xSemaphoreTake(s_lock, portMAX_DELAY);
        out->cfg_valid = s_cfg_valid;
        if (s_cfg_valid) {
            snprintf(out->active_codec, sizeof(out->active_codec), "%s", bt_codec_name(s_cfg.codec));
            out->sample_rate = s_cfg.sample_rate; out->channels = s_cfg.channels; out->bitrate = s_cfg.bitrate; out->sbc_bitpool = s_cfg.sbc_bitpool;
        }
        xSemaphoreGive(s_lock);
    }
}
