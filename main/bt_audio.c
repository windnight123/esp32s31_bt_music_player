#include "bt_audio.h"
#include <inttypes.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/queue.h"
#include "freertos/semphr.h"
#include "esp_bt.h"
#include "esp_bt_main.h"
#include "esp_bt_device.h"
#include "esp_gap_bt_api.h"
#include "esp_a2dp_api.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "esp_avrc_api.h"
#include "audio_player.h"
#include "a2dp_codec.h"
#include "protocol.h"
#include "bt_codec_policy.h"
#include "settings_store.h"
#include "nvs_flash.h"

static const char *TAG = "bt_audio";

enum { BT_MSG_SCAN = 1, BT_MSG_SCAN_STOP, BT_MSG_CONNECT, BT_MSG_DISCONNECT, BT_MSG_RECONCILE,
       BT_MSG_GAP_DISC_RES, BT_MSG_GAP_DISC_STATE, BT_MSG_GAP_AUTH, BT_MSG_GAP_PAIRING,
       BT_MSG_GAP_REMOTE_NAME, BT_MSG_A2D_CONN, BT_MSG_A2D_AUDIO, BT_MSG_A2D_MCC,
       BT_MSG_A2D_ACK, BT_MSG_A2D_PREF, BT_MSG_SET_CODEC, BT_MSG_AUTO_FALLBACK, BT_MSG_CAPS_READY,
       BT_MSG_AVRC_CONN, BT_MSG_AVRC_VOL_SET, BT_MSG_AVRC_VOL_REG, BT_MSG_AVRC_VOL_LOCAL,
       BT_MSG_AVRC_KEY, BT_MSG_AVRC_META, BT_MSG_AVRC_POS,
       BT_MSG_AVRC_CT_CONN, BT_MSG_AVRC_CT_FEAT, BT_MSG_AVRC_CT_RNCAP, BT_MSG_AVRC_CT_VOL, BT_MSG_AVRC_CT_VOLRSP };

enum { MCC_KIND_CFG = 1, MCC_KIND_SNK_CAPS = 2 };
enum { MEDIA_IDLE = 0, MEDIA_CHECKING, MEDIA_STARTING, MEDIA_STREAMING, MEDIA_STOPPING };

typedef struct {
    uint32_t type;
    union {
        struct { uint32_t seconds; } scan;
        struct { uint8_t bda[6]; char name[128]; } connect;
        struct { uint8_t bda[6]; char name[128]; uint32_t cod; int32_t rssi; uint8_t has_name; uint8_t audio; } disc;
        struct { uint8_t state; } disc_state;
        struct { uint8_t bda[6]; char name[128]; int32_t status; } auth;
        struct { uint8_t bda[6]; uint32_t num; uint8_t kind; } pairing;
        struct { uint8_t bda[6]; char name[128]; int32_t status; } remote_name;
        struct { uint8_t state; uint8_t bda[6]; uint16_t conn_hdl; uint8_t reason; uint16_t mtu; } a2d_conn;
        struct { uint8_t state; } a2d_audio;
        struct { uint8_t kind; uint16_t conn_hdl; esp_a2d_mcc_t mcc; } mcc;
        struct { uint8_t cmd; uint8_t status; } ack;
        struct { uint16_t conn_hdl; int32_t status; } pref;
        struct { uint8_t codec; } set_codec;
        struct { uint8_t connected; uint16_t conn_hdl; } avrc_conn;
        struct { uint8_t volume; } avrc_vol;
        struct { uint16_t conn_hdl; } avrc_reg;
        struct { uint8_t key_code; uint8_t key_state; } avrc_key;
        struct { char title[256]; uint32_t duration_ms; uint32_t position_ms; uint8_t state; } avrc_meta;
        struct { uint32_t position_ms; uint8_t state; } avrc_pos;
        struct { uint16_t feat_mask; } avrc_feat;
        struct { uint16_t bits; } avrc_caps;
    } u;
} bt_msg_t;

static SemaphoreHandle_t s_lock;
static QueueHandle_t s_msg_q;
static TaskHandle_t s_task;
static bool s_initialized;
static char s_init_error[48];
static bt_conn_state_t s_conn_state = BT_CONN_DISCONNECTED;
static bool s_scanning;
static bool s_codec_ready;
static bool s_pref_ok;
static bool s_cfg_good;
static char s_local_address[18] = "";
static char s_peer_address[18] = "";
static char s_peer_name[128] = "";
static uint8_t s_peer_bda[6];
static uint16_t s_conn_hdl;
static uint16_t s_media_mtu;
static bool s_audio_active;
static atomic_bool s_desired_stream = false;
static bool s_codec_switch_pending;
static bt_codec_t s_pending_codec = BT_CODEC_SBC;
static bool s_auto_fallback_active;
static bt_codec_t s_auto_from_codec = BT_CODEC_LHDC;
static bool s_fallback_pending;
static int64_t s_fallback_at_ms;
static atomic_int_fast64_t s_caps_last_ms;
static bool s_caps_ready;
static esp_a2d_mcc_t s_caps_wanted;
static atomic_uint s_peer_caps_mask;
static atomic_uint s_sep_reg_ok_mask;
static atomic_int s_last_sep_reg_fail;
static bool s_pref_requested;
static int s_last_disc_reason;
static int s_media_state = MEDIA_IDLE;
static uint8_t s_retry_cmd;
static int64_t s_retry_at_ms;
static bt_device_info_t s_devices[APP_MAX_SCAN_DEVICES];
static size_t s_device_count;
/* AVRCP TG bookkeeping (bt_mgr task only). */
static uint16_t s_avrc_conn_hdl;
static bool s_avrc_vol_notify;
/* AVRCP CT (controller) state for phone-style absolute volume. */
static esp_avrc_conn_hdl_t s_avrc_ct_conn_hdl;
static bool s_avrc_ct_absvol;
static uint8_t s_avrc_ct_last_raw;
static bool s_avrc_ct_last_valid;

static const char *media_state_name(int state)
{
    switch (state) {
    case MEDIA_CHECKING: return "checking";
    case MEDIA_STARTING: return "starting";
    case MEDIA_STREAMING: return "streaming";
    case MEDIA_STOPPING: return "stopping";
    default: return "idle";
    }
}

const char *bt_audio_conn_state_name(bt_conn_state_t state)
{
    switch (state) {
    case BT_CONN_CONNECTING: return "connecting";
    case BT_CONN_CONNECTED: return "connected";
    case BT_CONN_DISCONNECTING: return "disconnecting";
    default: return "disconnected";
    }
}

static void format_bda(const uint8_t bda[6], char out[18])
{
    snprintf(out, 18, "%02X:%02X:%02X:%02X:%02X:%02X", bda[0], bda[1], bda[2], bda[3], bda[4], bda[5]);
}

static bool parse_bda(const char *text, uint8_t out[6])
{
    unsigned int v[6];
    if (text == NULL) return false;
    if (sscanf(text, "%x:%x:%x:%x:%x:%x", &v[0], &v[1], &v[2], &v[3], &v[4], &v[5]) != 6) return false;
    for (int i = 0; i < 6; i++) { if (v[i] > 0xFF) return false; out[i] = (uint8_t)v[i]; }
    return true;
}

static int64_t now_ms(void) { return esp_timer_get_time() / 1000; }

/* Preferred codec saved by the user (default LHDC). */
static bt_codec_t saved_preferred_codec(void)
{
    char name[16] = {0};
    if (settings_store_get_codec(name, sizeof(name)) == ESP_OK) {
        bt_codec_t c;
        if (bt_codec_parse(name, &c)) return c;
    }
    return BT_CODEC_LHDC;
}

void bt_audio_get_status(bt_audio_status_t *out)
{
    if (out == NULL) return;
    memset(out, 0, sizeof(*out));
    if (s_lock == NULL) { snprintf(out->init_error, sizeof(out->init_error), "not_created"); return; }
    xSemaphoreTake(s_lock, portMAX_DELAY);
    out->initialized = s_initialized;
    snprintf(out->init_error, sizeof(out->init_error), "%s", s_init_error);
    out->conn_state = s_conn_state;
    out->scanning = s_scanning;
    out->codec_ready = s_codec_ready;
    snprintf(out->local_address, sizeof(out->local_address), "%s", s_local_address);
    snprintf(out->peer_address, sizeof(out->peer_address), "%s", s_peer_address);
    snprintf(out->peer_name, sizeof(out->peer_name), "%s", s_peer_name);
    out->stream_requested = atomic_load(&s_desired_stream);
    out->audio_active = s_audio_active;
    snprintf(out->media_state, sizeof(out->media_state), "%s", media_state_name(s_media_state));
    out->media_mtu = s_media_mtu;
    out->last_disc_reason = s_last_disc_reason;
    xSemaphoreGive(s_lock);
    bt_codec_t wanted = a2dp_codec_get_wanted();
    snprintf(out->selected_codec, sizeof(out->selected_codec), "%s", bt_codec_name(wanted));
    a2dp_codec_status_t cs; a2dp_codec_get_status(&cs);
    out->underruns = cs.underruns;
    out->bytes_supplied = cs.bytes_supplied;
    snprintf(out->active_codec, sizeof(out->active_codec), "%s", cs.active_codec);
    out->codec_sample_rate = cs.sample_rate;
    out->codec_channels = cs.channels;
    out->codec_bitrate = cs.bitrate;
    out->codec_packets = cs.packets_sent;
    out->codec_send_errors = cs.send_errors;
    out->codec_debug_stage = cs.debug_stage;
    out->codec_open_error = cs.open_error;
    out->enc_in_sz = cs.enc_in_sz;
    out->enc_out_sz = cs.enc_out_sz;
    out->enc_us_avg = cs.enc_us_avg;
    out->enc_us_max = cs.enc_us_max;
    out->tx_core = cs.tx_core;
    out->send_us_avg = cs.send_us_avg;
    out->send_us_max = cs.send_us_max;
    out->enc_frames = cs.enc_frames;
    out->cfg_valid = cs.cfg_valid;
    out->peer_caps_mask = atomic_load(&s_peer_caps_mask);
    out->sep_reg_ok_mask = atomic_load(&s_sep_reg_ok_mask);
    out->last_sep_reg_fail = atomic_load(&s_last_sep_reg_fail);
    out->sbc_sample_rate = (int)cs.sample_rate;
    out->sbc_channels = (int)cs.channels;
    out->sbc_bitpool_max = (int)cs.sbc_bitpool;
    xSemaphoreTake(s_lock, portMAX_DELAY);
    out->auto_fallback_active = s_auto_fallback_active;
    if (s_auto_fallback_active) {
        snprintf(out->fallback_from, sizeof(out->fallback_from), "%s", bt_codec_name(s_auto_from_codec));
        snprintf(out->fallback_to, sizeof(out->fallback_to), "%s", bt_codec_name(wanted));
    }
    xSemaphoreGive(s_lock);
}

size_t bt_audio_get_devices(bt_device_info_t *out, size_t max_devices)
{
    if (out == NULL || max_devices == 0 || s_lock == NULL) return 0;
    xSemaphoreTake(s_lock, portMAX_DELAY);
    size_t n = s_device_count < max_devices ? s_device_count : max_devices;
    if (n > 0) memcpy(out, s_devices, n * sizeof(*out));
    xSemaphoreGive(s_lock);
    return n;
}

static cJSON *device_json(const bt_device_info_t *d)
{
    cJSON *o = cJSON_CreateObject();
    cJSON_AddStringToObject(o, "address", d->address);
    cJSON_AddStringToObject(o, "name", d->name);
    cJSON_AddNumberToObject(o, "cod", (double)d->cod);
    cJSON_AddNumberToObject(o, "rssi", d->rssi);
    cJSON_AddBoolToObject(o, "audio", d->audio);
    cJSON_AddBoolToObject(o, "has_name", d->has_name);
    return o;
}

static void emit_bt_state_event(void)
{
    bt_audio_status_t st;
    bt_audio_get_status(&st);
    cJSON *d = cJSON_CreateObject();
    cJSON_AddBoolToObject(d, "initialized", st.initialized);
    cJSON_AddStringToObject(d, "init_error", st.init_error);
    cJSON_AddStringToObject(d, "conn_state", bt_audio_conn_state_name(st.conn_state));
    cJSON_AddBoolToObject(d, "scanning", st.scanning);
    cJSON_AddBoolToObject(d, "codec_ready", st.codec_ready);
    cJSON_AddStringToObject(d, "local_address", st.local_address);
    cJSON_AddStringToObject(d, "peer_address", st.peer_address);
    cJSON_AddStringToObject(d, "peer_name", st.peer_name);
    cJSON_AddBoolToObject(d, "stream_requested", st.stream_requested);
    cJSON_AddBoolToObject(d, "audio_active", st.audio_active);
    cJSON_AddStringToObject(d, "media_state", st.media_state);
    cJSON_AddNumberToObject(d, "underruns", st.underruns);
    cJSON_AddNumberToObject(d, "bytes_supplied", (double)st.bytes_supplied);
    cJSON_AddNumberToObject(d, "media_mtu", st.media_mtu);
    cJSON_AddNumberToObject(d, "sbc_sample_rate", st.sbc_sample_rate);
    cJSON_AddNumberToObject(d, "sbc_channels", st.sbc_channels);
    cJSON_AddNumberToObject(d, "sbc_bitpool_max", st.sbc_bitpool_max);
    cJSON_AddStringToObject(d, "selected_codec", st.selected_codec);
    cJSON_AddStringToObject(d, "active_codec", st.active_codec);
    cJSON_AddNumberToObject(d, "codec_sample_rate", st.codec_sample_rate);
    cJSON_AddNumberToObject(d, "codec_channels", st.codec_channels);
    cJSON_AddNumberToObject(d, "codec_bitrate", st.codec_bitrate);
    cJSON_AddNumberToObject(d, "codec_packets", st.codec_packets);
    cJSON_AddNumberToObject(d, "codec_send_errors", st.codec_send_errors);
    cJSON_AddNumberToObject(d, "codec_debug_stage", st.codec_debug_stage);
    cJSON_AddNumberToObject(d, "codec_open_error", st.codec_open_error);
    cJSON_AddNumberToObject(d, "peer_caps_mask", st.peer_caps_mask);
    cJSON_AddNumberToObject(d, "sep_reg_ok_mask", st.sep_reg_ok_mask);
    cJSON_AddNumberToObject(d, "last_sep_reg_fail", st.last_sep_reg_fail);
    cJSON_AddNumberToObject(d, "last_disc_reason", st.last_disc_reason);
    cJSON_AddBoolToObject(d, "cfg_valid", st.cfg_valid);
    cJSON_AddBoolToObject(d, "auto_fallback_active", st.auto_fallback_active);
    cJSON_AddStringToObject(d, "fallback_from", st.fallback_from);
    cJSON_AddStringToObject(d, "fallback_to", st.fallback_to);
    protocol_emit_event("bt_state", d);
}

static void emit_bt_error(const char *code)
{
    cJSON *d = cJSON_CreateObject();
    cJSON_AddStringToObject(d, "code", code);
    protocol_emit_event("bt_error", d);
}

static void recompute_codec_ready_locked(void)
{
    s_codec_ready = (s_conn_state == BT_CONN_CONNECTED) && s_pref_ok && s_cfg_good;
}

static void enqueue_msg(const bt_msg_t *m)
{
    if (s_msg_q == NULL) return;
    if (xQueueSend(s_msg_q, m, 0) != pdTRUE) {
        ESP_LOGW(TAG, "Bluetooth event queue full; dropped msg type %" PRIu32, m->type);
    }
}

static void gap_callback(esp_bt_gap_cb_event_t event, esp_bt_gap_cb_param_t *param)
{
    bt_msg_t m;
    memset(&m, 0, sizeof(m));
    switch (event) {
    case ESP_BT_GAP_DISC_RES_EVT: {
        m.type = BT_MSG_GAP_DISC_RES;
        memcpy(m.u.disc.bda, param->disc_res.bda, 6);
        m.u.disc.rssi = -127;
        m.u.disc.cod = 0;
        for (int i = 0; i < param->disc_res.num_prop; i++) {
            esp_bt_gap_dev_prop_t *p = &param->disc_res.prop[i];
            if (p->val == NULL) continue;
            if (p->type == ESP_BT_GAP_DEV_PROP_COD && p->len >= (int)sizeof(uint32_t)) {
                m.u.disc.cod = *(uint32_t *)p->val;
            } else if (p->type == ESP_BT_GAP_DEV_PROP_RSSI && p->len >= 1) {
                m.u.disc.rssi = *(int8_t *)p->val;
            } else if (p->type == ESP_BT_GAP_DEV_PROP_BDNAME && p->len > 0) {
                size_t n = (size_t)p->len; if (n > 127) n = 127;
                memcpy(m.u.disc.name, p->val, n); m.u.disc.name[n] = '\0';
                m.u.disc.has_name = 1;
            } else if (p->type == ESP_BT_GAP_DEV_PROP_EIR) {
                uint8_t *name = NULL;
                uint8_t len = 0;
                name = esp_bt_gap_resolve_eir_data((uint8_t *)p->val, ESP_BT_EIR_TYPE_CMPL_LOCAL_NAME, &len);
                if (name == NULL) name = esp_bt_gap_resolve_eir_data((uint8_t *)p->val, ESP_BT_EIR_TYPE_SHORT_LOCAL_NAME, &len);
                if (name != NULL && len > 0) {
                    size_t n = len > 127 ? 127 : len;
                    memcpy(m.u.disc.name, name, n); m.u.disc.name[n] = '\0'; m.u.disc.has_name = 1;
                }
            }
        }
        uint32_t service = esp_bt_gap_get_cod_srvc(m.u.disc.cod);
        m.u.disc.audio = (service & (ESP_BT_COD_SRVC_AUDIO | ESP_BT_COD_SRVC_RENDERING | ESP_BT_COD_SRVC_CAPTURING)) != 0 ? 1 : 0;
        enqueue_msg(&m);
        break;
    }
    case ESP_BT_GAP_DISC_STATE_CHANGED_EVT:
        m.type = BT_MSG_GAP_DISC_STATE;
        m.u.disc_state.state = (uint8_t)param->disc_st_chg.state;
        enqueue_msg(&m);
        break;
    case ESP_BT_GAP_AUTH_CMPL_EVT:
        m.type = BT_MSG_GAP_AUTH;
        memcpy(m.u.auth.bda, param->auth_cmpl.bda, 6);
        {
            size_t n = strnlen((const char *)param->auth_cmpl.device_name, sizeof(m.u.auth.name) - 1U);
            memcpy(m.u.auth.name, param->auth_cmpl.device_name, n);
            m.u.auth.name[n] = '\0';
        }
        m.u.auth.status = (int32_t)param->auth_cmpl.stat;
        enqueue_msg(&m);
        break;
    case ESP_BT_GAP_CFM_REQ_EVT:
        m.type = BT_MSG_GAP_PAIRING; m.u.pairing.kind = 1; m.u.pairing.num = param->cfm_req.num_val;
        memcpy(m.u.pairing.bda, param->cfm_req.bda, 6); enqueue_msg(&m);
        esp_bt_gap_ssp_confirm_reply(param->cfm_req.bda, true);
        break;
    case ESP_BT_GAP_PIN_REQ_EVT: {
        esp_bt_pin_code_t pin; memset(pin, 0, sizeof(pin));
        if (param->pin_req.min_16_digit) {
            esp_bt_gap_pin_reply(param->pin_req.bda, true, 16, pin);
        } else {
            memcpy(pin, "0000", 4); esp_bt_gap_pin_reply(param->pin_req.bda, true, 4, pin);
        }
        m.type = BT_MSG_GAP_PAIRING; m.u.pairing.kind = 2; m.u.pairing.num = 0;
        memcpy(m.u.pairing.bda, param->pin_req.bda, 6); enqueue_msg(&m);
        break;
    }
    case ESP_BT_GAP_KEY_NOTIF_EVT:
        m.type = BT_MSG_GAP_PAIRING; m.u.pairing.kind = 3; m.u.pairing.num = param->key_notif.passkey;
        memcpy(m.u.pairing.bda, param->key_notif.bda, 6); enqueue_msg(&m);
        break;
    case ESP_BT_GAP_KEY_REQ_EVT:
        m.type = BT_MSG_GAP_PAIRING; m.u.pairing.kind = 4; m.u.pairing.num = 0;
        memcpy(m.u.pairing.bda, param->key_req.bda, 6); enqueue_msg(&m);
        break;
    case ESP_BT_GAP_READ_REMOTE_NAME_EVT:
        m.type = BT_MSG_GAP_REMOTE_NAME;
        memcpy(m.u.remote_name.bda, param->read_rmt_name.bda, 6);
        m.u.remote_name.status = (int32_t)param->read_rmt_name.stat;
        {
            size_t n = strnlen((const char *)param->read_rmt_name.rmt_name, sizeof(m.u.remote_name.name) - 1U);
            memcpy(m.u.remote_name.name, param->read_rmt_name.rmt_name, n);
            m.u.remote_name.name[n] = '\0';
        }
        enqueue_msg(&m);
        break;
    default:
        break;
    }
}

static uint32_t bt_mcc_debug_mask(const esp_a2d_mcc_t *m)
{
    if (m->type == ESP_A2D_MCT_SBC) return 1U;
    if (m->type == ESP_A2D_MCT_M24) return 2U;
    if (m->type == ESP_A2D_MCT_NON_A2DP) {
        const esp_a2d_cie_vendor_t *v = &m->cie.vendor_info;
        static const uint8_t vid[4] = {0x3A, 0x05, 0x00, 0x00};
        static const uint8_t cid[2] = {0x35, 0x4C};
        if (v->value_len == 5 && memcmp(v->vendor_id, vid, 4) == 0 && memcmp(v->codec_id, cid, 2) == 0) return 4U;
        return 8U;
    }
    return 16U;
}

static void a2d_callback(esp_a2d_cb_event_t event, esp_a2d_cb_param_t *param)
{
    bt_msg_t m;
    memset(&m, 0, sizeof(m));
    switch (event) {
    case ESP_A2D_CONNECTION_STATE_EVT:
        m.type = BT_MSG_A2D_CONN;
        m.u.a2d_conn.state = (uint8_t)param->conn_stat.state;
        memcpy(m.u.a2d_conn.bda, param->conn_stat.remote_bda, 6);
        m.u.a2d_conn.conn_hdl = param->conn_stat.conn_hdl;
        m.u.a2d_conn.reason = (uint8_t)param->conn_stat.disc_rsn;
        m.u.a2d_conn.mtu = param->conn_stat.audio_mtu;
        enqueue_msg(&m);
        break;
    case ESP_A2D_AUDIO_STATE_EVT:
        m.type = BT_MSG_A2D_AUDIO; m.u.a2d_audio.state = (uint8_t)param->audio_stat.state;
        enqueue_msg(&m);
        break;
    case ESP_A2D_AUDIO_CFG_EVT:
        m.type = BT_MSG_A2D_MCC; m.u.mcc.kind = MCC_KIND_CFG;
        m.u.mcc.conn_hdl = param->audio_cfg.conn_hdl; m.u.mcc.mcc = param->audio_cfg.mcc;
        enqueue_msg(&m);
        break;
    case ESP_A2D_MEDIA_CTRL_ACK_EVT:
        m.type = BT_MSG_A2D_ACK; m.u.ack.cmd = (uint8_t)param->media_ctrl_stat.cmd;
        m.u.ack.status = (uint8_t)param->media_ctrl_stat.status; enqueue_msg(&m);
        break;
    case ESP_A2D_REPORT_SNK_CODEC_CAPS_EVT:
        m.type = BT_MSG_A2D_MCC; m.u.mcc.kind = MCC_KIND_SNK_CAPS;
        m.u.mcc.conn_hdl = param->a2d_report_snk_codec_caps_stat.conn_hdl;
        m.u.mcc.mcc = param->a2d_report_snk_codec_caps_stat.mcc;
        atomic_fetch_or(&s_peer_caps_mask, bt_mcc_debug_mask(&m.u.mcc.mcc));
        atomic_store(&s_caps_last_ms, esp_timer_get_time() / 1000);
        enqueue_msg(&m);
        break;
    case ESP_A2D_SRC_SET_PREF_MCC_EVT:
        m.type = BT_MSG_A2D_PREF; m.u.pref.conn_hdl = param->a2d_set_pref_mcc_stat.conn_hdl;
        m.u.pref.status = (int32_t)param->a2d_set_pref_mcc_stat.set_status; enqueue_msg(&m);
        break;
    case ESP_A2D_SEP_REG_STATE_EVT: {
        uint8_t seid = param->a2d_sep_reg_stat.seid;
        int state = (int)param->a2d_sep_reg_stat.reg_state;
        if (seid < 8) {
            if (state == ESP_A2D_SEP_REG_SUCCESS) atomic_fetch_or(&s_sep_reg_ok_mask, 1U << seid);
            else { atomic_fetch_and(&s_sep_reg_ok_mask, ~(1U << seid)); atomic_store(&s_last_sep_reg_fail, (int32_t)((seid << 8) | state)); }
        }
        break;
    }
    case ESP_A2D_REPORT_SNK_ALL_CODEC_CAPS_EVT: {
        uint32_t mask = 0;
        const esp_a2d_sep_mcc_t *arr = param->a2d_report_snk_all_codec_caps_stat.sep_mcc;
        uint8_t n = param->a2d_report_snk_all_codec_caps_stat.sep_num;
        for (uint8_t i = 0; i < n && arr != NULL; i++) mask |= bt_mcc_debug_mask(&arr[i].mcc);
        atomic_fetch_or(&s_peer_caps_mask, mask);
        if (mask != 0) {
            atomic_store(&s_caps_last_ms, esp_timer_get_time() / 1000);
            /* Signal the manager task to evaluate automatic codec fallback. */
            bt_msg_t cm; memset(&cm, 0, sizeof(cm)); cm.type = BT_MSG_CAPS_READY; enqueue_msg(&cm);
        }
        break;
    }
    default:
        break;
    }
}

static esp_err_t issue_media_ctrl(uint8_t cmd)
{
    esp_err_t err = esp_a2d_media_ctrl((esp_a2d_media_ctrl_t)cmd);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "esp_a2d_media_ctrl(%u) failed: %s", cmd, esp_err_to_name(err));
    }
    return err;
}

static void emit_stream_event(void)
{
    bt_audio_status_t st; bt_audio_get_status(&st);
    cJSON *d = cJSON_CreateObject();
    cJSON_AddStringToObject(d, "media_state", st.media_state);
    cJSON_AddBoolToObject(d, "audio_active", st.audio_active);
    cJSON_AddBoolToObject(d, "stream_requested", st.stream_requested);
    cJSON_AddNumberToObject(d, "underruns", st.underruns);
    cJSON_AddNumberToObject(d, "bytes_supplied", (double)st.bytes_supplied);
    protocol_emit_event("bt_stream", d);
}

static void emit_scan_done(void)
{
    cJSON *d = cJSON_CreateObject();
    cJSON_AddNumberToObject(d, "device_count", (double)s_device_count);
    protocol_emit_event("bt_scan_done", d);
}

/* Newer Bluedroid rejects set_pref_mcc until the peer is opened. Sink caps often
 * arrive while CONNECTING, so cache the wanted codec caps and apply once CONNECTED. */
static void apply_preferred_codec(void)
{
    esp_a2d_mcc_t caps; uint16_t hdl = 0; bool have = false;
    xSemaphoreTake(s_lock, portMAX_DELAY);
    if (s_caps_ready && !s_pref_requested && s_conn_state == BT_CONN_CONNECTED) {
        caps = s_caps_wanted; hdl = s_conn_hdl; have = true; s_pref_requested = true;
    }
    xSemaphoreGive(s_lock);
    if (!have || hdl == 0) return;
    esp_a2d_mcc_t pref; memset(&pref, 0, sizeof(pref));
    esp_err_t br = a2dp_codec_build_pref(&caps, &pref);
    if (br != ESP_OK) {
        xSemaphoreTake(s_lock, portMAX_DELAY); s_pref_requested = false; s_fallback_pending = true; s_fallback_at_ms = now_ms() + 100; xSemaphoreGive(s_lock);
        return;
    }
    esp_err_t err = esp_a2d_source_set_pref_mcc(hdl, &pref);
    if (err != ESP_OK) {
        xSemaphoreTake(s_lock, portMAX_DELAY); s_pref_requested = false; s_fallback_pending = true; s_fallback_at_ms = now_ms() + 100; xSemaphoreGive(s_lock);
        emit_bt_error("set_pref_mcc_failed"); ESP_LOGE(TAG, "set_pref_mcc: %s", esp_err_to_name(err));
    } else {
        ESP_LOGI(TAG, "requested preferred codec=%s after link opened", bt_codec_name(a2dp_codec_get_wanted()));
    }
}

/* Automatic fallback: when the preferred codec cannot be used with this sink,
 * downgrade strictly (LHDC->AAC->SBC) using the peer capability mask. */
static bool try_auto_fallback(const char *reason)
{
    bt_codec_t current = a2dp_codec_get_wanted();
    uint32_t mask = atomic_load(&s_peer_caps_mask);
    bt_codec_policy_t next = bt_codec_policy_next_fallback((bt_codec_policy_t)current, mask);
    if (next >= BT_CODEC_POLICY_COUNT) {
        ESP_LOGW(TAG, "no lower codec to fall back to from %s (mask=0x%x, %s)",
                 bt_codec_name(current), (unsigned)mask, reason);
        emit_bt_error("codec_no_fallback");
        return false;
    }
    bt_codec_t target = (bt_codec_t)next;
    /* Do not downgrade below SBC; SBC is always last. */
    if (target == current) return false;
    bt_msg_t m; memset(&m, 0, sizeof(m));
    m.type = BT_MSG_AUTO_FALLBACK; m.u.set_codec.codec = (uint8_t)target;
    if (xQueueSend(s_msg_q, &m, 0) != pdTRUE) return false;
    {
        cJSON *d = cJSON_CreateObject();
        cJSON_AddStringToObject(d, "from", bt_codec_name(current));
        cJSON_AddStringToObject(d, "to", bt_codec_name(target));
        cJSON_AddStringToObject(d, "reason", reason);
        protocol_emit_event("bt_codec_fallback", d);
    }
    ESP_LOGI(TAG, "auto fallback %s -> %s (%s)", bt_codec_name(current), bt_codec_name(target), reason);
    return true;
}

/* ------------------------------------------------------------------------- */
/* AVRCP Target (TG): now-playing metadata + absolute volume.                  */
/* Bluedroid TG's public API only covers passthrough/notify; GET_ELEMENT_ATTR  */
/* and GET_PLAY_STATUS are answered by the vendor-IDF extension in btc_avrc.c  */
/* (btc_avrc_tg_set_metadata / btc_avrc_tg_set_play_status).                   */
/* ------------------------------------------------------------------------- */
extern void btc_avrc_tg_set_metadata(const char *title, const char *artist, const char *album, uint32_t song_len_ms);
extern void btc_avrc_tg_set_play_status(uint32_t song_pos_ms, uint8_t play_status);

static uint8_t avrc_vol_pct_to_raw(int pct)
{
    if (pct < 0) pct = 0;
    if (pct > 100) pct = 100;
    return (uint8_t)((pct * 127 + 50) / 100);
}

static uint8_t avrc_play_state_from_player(uint8_t state)
{
    switch (state) {
    case AUDIO_PLAYER_PLAYING: return 0x01;  /* AVRC_PLAYSTATE_PLAYING */
    case AUDIO_PLAYER_PAUSED:  return 0x02;  /* AVRC_PLAYSTATE_PAUSED */
    case AUDIO_PLAYER_STOPPED: return 0x00;  /* AVRC_PLAYSTATE_STOPPED */
    default: return 0xFF;                    /* AVRC_PLAYSTATE_ERROR */
    }
}

static void avrc_tg_callback(esp_avrc_tg_cb_event_t event, esp_avrc_tg_cb_param_t *param)
{
    bt_msg_t m; memset(&m, 0, sizeof(m));
    switch (event) {
    case ESP_AVRC_TG_CONNECTION_STATE_EVT:
        m.type = BT_MSG_AVRC_CONN;
        m.u.avrc_conn.connected = param->conn_stat.connected ? 1 : 0;
        m.u.avrc_conn.conn_hdl = param->conn_stat.conn_hdl;
        break;
    case ESP_AVRC_TG_SET_ABSOLUTE_VOLUME_CMD_EVT:
        m.type = BT_MSG_AVRC_VOL_SET;
        m.u.avrc_vol.volume = param->set_abs_vol.volume;
        break;
    case ESP_AVRC_TG_REGISTER_NOTIFICATION_EVT:
        if (param->reg_ntf.event_id != ESP_AVRC_RN_VOLUME_CHANGE) {
            ESP_LOGI(TAG, "AVRCP TG register other evt=%d (ignored)", (int)param->reg_ntf.event_id);
            return;
        }
        m.type = BT_MSG_AVRC_VOL_REG;
        m.u.avrc_reg.conn_hdl = param->reg_ntf.conn_hdl;
        break;
    case ESP_AVRC_TG_PASSTHROUGH_CMD_EVT:
        m.type = BT_MSG_AVRC_KEY;
        m.u.avrc_key.key_code = param->psth_cmd.key_code;
        m.u.avrc_key.key_state = param->psth_cmd.key_state;
        break;
    default:
        return;
    }
    enqueue_msg(&m);
}

static void avrc_ct_callback(esp_avrc_ct_cb_event_t event, esp_avrc_ct_cb_param_t *param)
{
    bt_msg_t m; memset(&m, 0, sizeof(m));
    switch (event) {
    case ESP_AVRC_CT_CONNECTION_STATE_EVT:
        m.type = BT_MSG_AVRC_CT_CONN;
        m.u.avrc_conn.connected = param->conn_stat.connected ? 1 : 0;
        m.u.avrc_conn.conn_hdl = param->conn_stat.conn_hdl;
        break;
    case ESP_AVRC_CT_REMOTE_FEATURES_EVT:
        m.type = BT_MSG_AVRC_CT_FEAT;
        m.u.avrc_feat.feat_mask = param->rmt_feats.feat_mask;
        break;
    case ESP_AVRC_CT_GET_RN_CAPABILITIES_RSP_EVT:
        m.type = BT_MSG_AVRC_CT_RNCAP;
        m.u.avrc_caps.bits = param->get_rn_caps_rsp.evt_set.bits;
        break;
    case ESP_AVRC_CT_CHANGE_NOTIFY_EVT:
        if (param->change_ntf.event_id != ESP_AVRC_RN_VOLUME_CHANGE) return;
        m.type = BT_MSG_AVRC_CT_VOL;
        m.u.avrc_vol.volume = param->change_ntf.event_parameter.volume;
        break;
    case ESP_AVRC_CT_SET_ABSOLUTE_VOLUME_RSP_EVT:
        m.type = BT_MSG_AVRC_CT_VOLRSP;
        m.u.avrc_vol.volume = param->set_volume_rsp.volume;
        break;
    default:
        return;
    }
    enqueue_msg(&m);
}

static bool handle_msg(bt_msg_t *m, bool *should_emit_state, bool *should_emit_stream)
{
    if (m->type == BT_MSG_AVRC_CT_CONN) {
        if (m->u.avrc_conn.connected) {
            s_avrc_ct_conn_hdl = m->u.avrc_conn.conn_hdl;
            s_avrc_ct_absvol = false; s_avrc_ct_last_valid = false;
            esp_err_t rr = esp_avrc_ct_send_get_rn_capabilities_cmd_by_handle(s_avrc_ct_conn_hdl, 0);
            ESP_LOGI(TAG, "AVRCP CT up hdl=%u, getcaps %s", (unsigned)s_avrc_ct_conn_hdl, esp_err_to_name(rr));
        } else {
            s_avrc_ct_conn_hdl = 0; s_avrc_ct_absvol = false; s_avrc_ct_last_valid = false;
            ESP_LOGI(TAG, "AVRCP CT down");
        }
        return false;
    }
    if (m->type == BT_MSG_AVRC_CT_FEAT) {
        s_avrc_ct_absvol = (m->u.avrc_feat.feat_mask & ESP_AVRC_FEAT_ADV_CTRL) != 0;
        ESP_LOGI(TAG, "AVRCP CT remote feat=0x%04x absvol=%d", (unsigned)m->u.avrc_feat.feat_mask, s_avrc_ct_absvol);
        if (s_avrc_ct_absvol && s_avrc_ct_conn_hdl != 0) {
            audio_player_status_t st; audio_player_get_status(&st);
            uint8_t raw = avrc_vol_pct_to_raw(st.volume);
            esp_err_t rr = esp_avrc_ct_send_set_absolute_volume_cmd_by_handle(s_avrc_ct_conn_hdl, 2, raw);
            if (rr == ESP_OK) { s_avrc_ct_last_raw = raw; s_avrc_ct_last_valid = true; }
            ESP_LOGI(TAG, "AVRCP CT initial set abs vol raw=%u -> %s", (unsigned)raw, esp_err_to_name(rr));
        }
        return false;
    }
    if (m->type == BT_MSG_AVRC_CT_RNCAP) {
        esp_avrc_rn_evt_cap_mask_t ev = {0};
        ev.bits = m->u.avrc_caps.bits;
        if (esp_avrc_rn_evt_bit_mask_operation(ESP_AVRC_BIT_MASK_OP_TEST, &ev, ESP_AVRC_RN_VOLUME_CHANGE) && s_avrc_ct_conn_hdl != 0) {
            esp_err_t rr = esp_avrc_ct_send_register_notification_cmd_by_handle(s_avrc_ct_conn_hdl, 1, ESP_AVRC_RN_VOLUME_CHANGE, 0);
            ESP_LOGI(TAG, "AVRCP CT register volume notification -> %s", esp_err_to_name(rr));
        }
        return false;
    }
    if (m->type == BT_MSG_AVRC_CT_VOL) {
        uint8_t raw = m->u.avrc_vol.volume;
        int pct = ((int)raw * 100 + 63) / 127;
        s_avrc_ct_last_raw = raw; s_avrc_ct_last_valid = true;
        ESP_LOGI(TAG, "AVRCP CT volume notify raw=%u -> pct=%d", (unsigned)raw, pct);
        audio_player_set_volume(pct);
        (void)audio_player_persist_volume();
        cJSON *vv = cJSON_CreateObject(); cJSON_AddNumberToObject(vv, "value", pct);
        protocol_emit_event("playback_volume", vv);
        if (s_avrc_ct_conn_hdl != 0) (void)esp_avrc_ct_send_register_notification_cmd_by_handle(s_avrc_ct_conn_hdl, 1, ESP_AVRC_RN_VOLUME_CHANGE, 0);
        return false;
    }
    if (m->type == BT_MSG_AVRC_CT_VOLRSP) {
        s_avrc_ct_last_raw = m->u.avrc_vol.volume; s_avrc_ct_last_valid = true;
        ESP_LOGI(TAG, "AVRCP CT set abs vol rsp raw=%u", (unsigned)s_avrc_ct_last_raw);
        return false;
    }
    if (m->type == BT_MSG_AVRC_CONN) {
        s_avrc_conn_hdl = m->u.avrc_conn.connected ? m->u.avrc_conn.conn_hdl : 0;
        s_avrc_vol_notify = false;
        ESP_LOGI(TAG, "AVRCP TG link %s (hdl=%u)", m->u.avrc_conn.connected ? "up" : "down", (unsigned)s_avrc_conn_hdl);
        return false;
    }
    if (m->type == BT_MSG_AVRC_VOL_SET) {
        ESP_LOGI(TAG, "AVRCP TG set_abs_vol raw=%u", (unsigned)m->u.avrc_vol.volume);
        int pct = ((int)m->u.avrc_vol.volume * 100 + 63) / 127;
        audio_player_set_volume(pct);
        (void)audio_player_persist_volume();
        cJSON *v = cJSON_CreateObject(); cJSON_AddNumberToObject(v, "value", pct);
        protocol_emit_event("playback_volume", v);
        return false;
    }
    if (m->type == BT_MSG_AVRC_VOL_REG) {
        s_avrc_conn_hdl = m->u.avrc_reg.conn_hdl;
        s_avrc_vol_notify = true;
        audio_player_status_t st; audio_player_get_status(&st);
        esp_avrc_rn_param_t rn; memset(&rn, 0, sizeof(rn));
        rn.volume = avrc_vol_pct_to_raw(st.volume);
        esp_err_t rr = esp_avrc_tg_send_rn_rsp_by_handle(s_avrc_conn_hdl, ESP_AVRC_RN_VOLUME_CHANGE,
                                                         ESP_AVRC_RN_RSP_INTERIM, &rn);
        ESP_LOGI(TAG, "AVRCP TG vol notify reg hdl=%u, INTERIM %s (vol=%u)",
                 (unsigned)s_avrc_conn_hdl, esp_err_to_name(rr), (unsigned)rn.volume);
        return false;
    }
    if (m->type == BT_MSG_AVRC_VOL_LOCAL) {
        if (s_avrc_ct_conn_hdl != 0 && s_avrc_ct_absvol) {
            uint8_t raw = avrc_vol_pct_to_raw((int)m->u.avrc_vol.volume);
            if (!s_avrc_ct_last_valid || raw != s_avrc_ct_last_raw) {
                esp_err_t rr = esp_avrc_ct_send_set_absolute_volume_cmd_by_handle(s_avrc_ct_conn_hdl, 2, raw);
                if (rr == ESP_OK) { s_avrc_ct_last_raw = raw; s_avrc_ct_last_valid = true; }
                ESP_LOGI(TAG, "AVRCP CT set abs vol raw=%u -> %s", (unsigned)raw, esp_err_to_name(rr));
            }
        }
        if (s_avrc_vol_notify && s_avrc_conn_hdl != 0) {
            ESP_LOGI(TAG, "AVRCP TG send vol CHANGED pct=%u", (unsigned)m->u.avrc_vol.volume);
            esp_avrc_rn_param_t rn; memset(&rn, 0, sizeof(rn));
            rn.volume = avrc_vol_pct_to_raw((int)m->u.avrc_vol.volume);
            if (esp_avrc_tg_send_rn_rsp_by_handle(s_avrc_conn_hdl, ESP_AVRC_RN_VOLUME_CHANGE,
                                                  ESP_AVRC_RN_RSP_CHANGED, &rn) == ESP_OK) {
                s_avrc_vol_notify = false;
            }
        }
        return false;
    }
    if (m->type == BT_MSG_AVRC_KEY) {
        ESP_LOGI(TAG, "AVRCP TG passthrough key=0x%02x state=%u",
                 (unsigned)m->u.avrc_key.key_code, (unsigned)m->u.avrc_key.key_state);
        if (m->u.avrc_key.key_state == 0) {   /* 0 = PRESSED */
            switch (m->u.avrc_key.key_code) {
            case ESP_AVRC_PT_CMD_PLAY:
            case ESP_AVRC_PT_CMD_PAUSE: (void)audio_player_toggle_play_pause(); break;
            case ESP_AVRC_PT_CMD_STOP: (void)audio_player_stop(); break;
            case ESP_AVRC_PT_CMD_FORWARD: (void)audio_player_next(); break;
            case ESP_AVRC_PT_CMD_BACKWARD: (void)audio_player_prev(); break;
            case ESP_AVRC_PT_CMD_VOL_UP:
            case ESP_AVRC_PT_CMD_VOL_DOWN: {
                /* AVRCP 1.3 headsets send volume keys as passthrough, not as
                 * SET_ABSOLUTE_VOLUME. Step software volume by 5%. */
                audio_player_status_t st; audio_player_get_status(&st);
                int nv = st.volume + (m->u.avrc_key.key_code == ESP_AVRC_PT_CMD_VOL_UP ? 5 : -5);
                if (nv < 0) nv = 0;
                if (nv > 100) nv = 100;
                if (nv != st.volume) {
                    audio_player_set_volume(nv);
                    (void)audio_player_persist_volume();
                    cJSON *vv = cJSON_CreateObject(); cJSON_AddNumberToObject(vv, "value", nv);
                    protocol_emit_event("playback_volume", vv);
                }
                break;
            }
            default: break;
            }
        }
        return false;
    }
    if (m->type == BT_MSG_AVRC_META) {
        btc_avrc_tg_set_metadata(m->u.avrc_meta.title, "", "", m->u.avrc_meta.duration_ms);
        btc_avrc_tg_set_play_status(m->u.avrc_meta.position_ms,
                                    avrc_play_state_from_player(m->u.avrc_meta.state));
        return false;
    }
    if (m->type == BT_MSG_AVRC_POS) {
        btc_avrc_tg_set_play_status(m->u.avrc_pos.position_ms,
                                    avrc_play_state_from_player(m->u.avrc_pos.state));
        return false;
    }
    if (m->type == BT_MSG_CAPS_READY) {
        bt_codec_t wanted = a2dp_codec_get_wanted();
        uint32_t mask = atomic_load(&s_peer_caps_mask);
        if (!bt_codec_policy_peer_supports((bt_codec_policy_t)wanted, mask)) {
            /* Confirm on the next mgr poll that capabilities stopped arriving,
             * so a multi-part reports do not cause an early downgrade. */
            xSemaphoreTake(s_lock, portMAX_DELAY);
            s_fallback_pending = true;
            s_fallback_at_ms = now_ms() + 250;
            xSemaphoreGive(s_lock);
            ESP_LOGI(TAG, "peer lacks preferred %s (mask=0x%x); will fall back shortly", bt_codec_name(wanted), (unsigned)mask);
        }
        return false;
    }
    if (m->type == BT_MSG_AUTO_FALLBACK) {
        /* Automatic downgrade: switch from the wanted codec to the next
         * lower-priority codec that the peer advertised, then reconnect.
         * Only one retry chain is allowed per connection attempt (LHDC->AAC->SBC). */
        bt_codec_t target = (bt_codec_t)m->u.set_codec.codec;
        bt_codec_t current = a2dp_codec_get_wanted();
        bool do_disc = false;
        xSemaphoreTake(s_lock, portMAX_DELAY);
        s_fallback_pending = false;
        if (target < BT_CODEC_COUNT && target < current) {
            s_auto_from_codec = current;
            s_auto_fallback_active = true;
            if (s_conn_state == BT_CONN_DISCONNECTED) {
                a2dp_codec_set_wanted(target);
                s_codec_switch_pending = false;   /* connecting directly below; avoid duplicate reconnect */
                s_conn_state = BT_CONN_CONNECTING;
                s_pref_ok = false; s_cfg_good = false; s_codec_ready = false;
                s_caps_ready = false; s_pref_requested = false; s_retry_cmd = 0;
                atomic_store(&s_desired_stream, false);
                *should_emit_state = true;
                xSemaphoreGive(s_lock);
                esp_err_t err = esp_a2d_source_connect(s_peer_bda);
                if (err != ESP_OK) {
                    xSemaphoreTake(s_lock, portMAX_DELAY);
                    s_conn_state = BT_CONN_DISCONNECTED; s_codec_switch_pending = false;
                    s_auto_fallback_active = false;
                    xSemaphoreGive(s_lock);
                    emit_bt_error("fallback_reconnect_failed");
                }
                return false;
            }
            if (s_conn_state == BT_CONN_CONNECTED) {
                s_pending_codec = target;
                s_codec_switch_pending = true;
                s_conn_state = BT_CONN_DISCONNECTING; s_codec_ready = false; s_pref_ok = false; s_cfg_good = false; s_retry_cmd = 0;
                atomic_store(&s_desired_stream, false);
                do_disc = true;
            }
        }
        xSemaphoreGive(s_lock);
        if (do_disc) {
            a2dp_codec_stream_stop();
            esp_err_t err = esp_a2d_source_disconnect(s_peer_bda);
            if (err != ESP_OK) {
                xSemaphoreTake(s_lock, portMAX_DELAY);
                s_conn_state = BT_CONN_CONNECTED; s_codec_switch_pending = false; s_auto_fallback_active = false;
                s_codec_ready = false; s_pref_ok = false; s_cfg_good = false;
                xSemaphoreGive(s_lock);
                emit_bt_error("fallback_disconnect_failed");
            }
        }
        *should_emit_state = true;
        return false;
    }
    if (m->type == BT_MSG_SET_CODEC) {
        bt_codec_t target = (bt_codec_t)m->u.set_codec.codec;
        bt_codec_t current = a2dp_codec_get_wanted();
        bool do_disc = false;
        xSemaphoreTake(s_lock, portMAX_DELAY);
        /* A manual codec choice cancels any automatic fallback tracking. */
        s_auto_fallback_active = false;
        s_fallback_pending = false;
        if (s_conn_state == BT_CONN_DISCONNECTED) {
            if (target != current) {
                a2dp_codec_set_wanted(target);
                s_pref_ok = false; s_cfg_good = false; s_codec_ready = false;
            }
        } else if (s_conn_state == BT_CONN_CONNECTED && target != current) {
            s_pending_codec = target; s_codec_switch_pending = true;
            s_conn_state = BT_CONN_DISCONNECTING; s_codec_ready = false; s_pref_ok = false; s_cfg_good = false; s_retry_cmd = 0;
            atomic_store(&s_desired_stream, false);
            do_disc = true;
        }
        xSemaphoreGive(s_lock);
        if (do_disc) {
            a2dp_codec_stream_stop();
            esp_err_t err = esp_a2d_source_disconnect(s_peer_bda);
            if (err != ESP_OK) {
                xSemaphoreTake(s_lock, portMAX_DELAY);
                s_conn_state = BT_CONN_CONNECTED; s_codec_switch_pending = false; s_codec_ready = false; s_pref_ok = false; s_cfg_good = false;
                xSemaphoreGive(s_lock);
                emit_bt_error("codec_switch_disconnect_failed");
            }
        }
        *should_emit_state = true;
        return false;
    }
    if (m->type == BT_MSG_SCAN) {
        bool ok = true;
        xSemaphoreTake(s_lock, portMAX_DELAY);
        if (s_conn_state != BT_CONN_DISCONNECTED) { ok = false; } else {
            s_device_count = 0; s_scanning = true;
        }
        xSemaphoreGive(s_lock);
        if (!ok) { emit_bt_error("bt_busy"); return false; }
        int units = (int)((m->u.scan.seconds * 10U + 12U) / 13U);
        if (units < 2) units = 2;
        if (units > 30) units = 30;
        esp_err_t err = esp_bt_gap_start_discovery(ESP_BT_INQ_MODE_GENERAL_INQUIRY, (int)units, 0);
        if (err != ESP_OK) {
            xSemaphoreTake(s_lock, portMAX_DELAY); s_scanning = false; xSemaphoreGive(s_lock);
            emit_bt_error("scan_start_failed"); emit_scan_done(); emit_bt_state_event();
        } else {
            *should_emit_state = true;
        }
        return false;
    }
    if (m->type == BT_MSG_SCAN_STOP) {
        bool scanning; xSemaphoreTake(s_lock, portMAX_DELAY); scanning = s_scanning; xSemaphoreGive(s_lock);
        if (scanning) esp_bt_gap_cancel_discovery();
        return false;
    }
    if (m->type == BT_MSG_CONNECT) {
        bool ok = true; char addr[18];
        xSemaphoreTake(s_lock, portMAX_DELAY);
        if (s_conn_state != BT_CONN_DISCONNECTED) ok = false; else {
            memcpy(s_peer_bda, m->u.connect.bda, 6); format_bda(s_peer_bda, s_peer_address);
            if (m->u.connect.name[0]) snprintf(s_peer_name, sizeof(s_peer_name), "%s", m->u.connect.name);
            (void)settings_store_remember_device(s_peer_address, s_peer_name);
            (void)settings_store_set_last_device(s_peer_address);
            s_conn_state = BT_CONN_CONNECTING; s_codec_ready = false; s_pref_ok = false; s_cfg_good = false;
            s_audio_active = false; s_media_state = MEDIA_IDLE; s_media_mtu = 0;
            s_caps_ready = false; s_pref_requested = false;
            atomic_store(&s_peer_caps_mask, 0); atomic_store(&s_last_sep_reg_fail, 0);
            atomic_store(&s_desired_stream, false);
            snprintf(addr, sizeof(addr), "%s", s_peer_address);
        }
        xSemaphoreGive(s_lock);
        if (!ok) { emit_bt_error("bt_busy"); return false; }
        *should_emit_state = true;
        esp_err_t err = esp_a2d_source_connect(s_peer_bda);
        if (err != ESP_OK) {
            xSemaphoreTake(s_lock, portMAX_DELAY); s_conn_state = BT_CONN_DISCONNECTED; xSemaphoreGive(s_lock);
            emit_bt_error("connect_request_failed"); *should_emit_state = true;
        }
        return false;
    }
    if (m->type == BT_MSG_DISCONNECT) {
        bool do_disc = false;
        xSemaphoreTake(s_lock, portMAX_DELAY);
        if (s_conn_state == BT_CONN_CONNECTED || s_conn_state == BT_CONN_CONNECTING) { s_conn_state = BT_CONN_DISCONNECTING; do_disc = true; }
        xSemaphoreGive(s_lock);
        if (do_disc) { *should_emit_state = true; esp_a2d_source_disconnect(s_peer_bda); }
        return false;
    }
    if (m->type == BT_MSG_RECONCILE) return false;
    if (m->type == BT_MSG_GAP_DISC_STATE) {
        if (m->u.disc_state.state == ESP_BT_GAP_DISCOVERY_STOPPED) {
            bool was; xSemaphoreTake(s_lock, portMAX_DELAY); was = s_scanning; s_scanning = false; xSemaphoreGive(s_lock);
            if (was) { emit_scan_done(); *should_emit_state = true; }
        } else if (m->u.disc_state.state == ESP_BT_GAP_DISCOVERY_STARTED) {
            xSemaphoreTake(s_lock, portMAX_DELAY); s_scanning = true; xSemaphoreGive(s_lock); *should_emit_state = true;
        }
        return false;
    }
    if (m->type == BT_MSG_GAP_DISC_RES) {
        char addr[18]; format_bda(m->u.disc.bda, addr);
        bt_device_info_t dev; memset(&dev, 0, sizeof(dev));
        snprintf(dev.address, sizeof(dev.address), "%s", addr);
        size_t idx = s_device_count;
        xSemaphoreTake(s_lock, portMAX_DELAY);
        for (size_t i = 0; i < s_device_count; i++) if (memcmp(s_devices[i].address, addr, 18) == 0) { idx = i; break; }
        if (idx == s_device_count && s_device_count < APP_MAX_SCAN_DEVICES) { s_device_count++; memset(&s_devices[idx], 0, sizeof(s_devices[idx])); snprintf(s_devices[idx].address, 18, "%s", addr); }
        if (idx < s_device_count) {
            bt_device_info_t *d = &s_devices[idx];
            d->cod = m->u.disc.cod; d->rssi = m->u.disc.rssi; d->audio = m->u.disc.audio != 0;
            if (m->u.disc.has_name && m->u.disc.name[0]) { snprintf(d->name, sizeof(d->name), "%s", m->u.disc.name); d->has_name = true; }
            dev = *d;
        }
        xSemaphoreGive(s_lock);
        if (idx < APP_MAX_SCAN_DEVICES && dev.address[0]) { cJSON *d = cJSON_CreateObject(); cJSON_AddItemToObject(d, "device", device_json(&dev)); protocol_emit_event("bt_device", d); }
        return false;
    }
    if (m->type == BT_MSG_GAP_REMOTE_NAME) {
        if (m->u.remote_name.status == 0 && m->u.remote_name.name[0]) {
            char addr[18]; format_bda(m->u.remote_name.bda, addr);
            bt_device_info_t dev; bool found = false; bool peer_name_updated = false;
            xSemaphoreTake(s_lock, portMAX_DELAY);
            for (size_t i = 0; i < s_device_count; i++) if (memcmp(s_devices[i].address, addr, 18) == 0) { snprintf(s_devices[i].name, sizeof(s_devices[i].name), "%s", m->u.remote_name.name); s_devices[i].has_name = true; dev = s_devices[i]; found = true; break; }
            if (strcmp(s_peer_address, addr) == 0) { snprintf(s_peer_name, sizeof(s_peer_name), "%s", m->u.remote_name.name); peer_name_updated = true; }
            xSemaphoreGive(s_lock);
            if (found) { cJSON *d = cJSON_CreateObject(); cJSON_AddItemToObject(d, "device", device_json(&dev)); protocol_emit_event("bt_device", d); }
            if (peer_name_updated) *should_emit_state = true;
        }
        return false;
    }
    if (m->type == BT_MSG_GAP_AUTH) {
        char addr[18]; format_bda(m->u.auth.bda, addr);
        xSemaphoreTake(s_lock, portMAX_DELAY);
        if (s_peer_address[0] == '\0' || strcmp(s_peer_address, addr) == 0) {
            memcpy(s_peer_bda, m->u.auth.bda, 6);
            snprintf(s_peer_address, sizeof(s_peer_address), "%s", addr);
        }
        if (m->u.auth.status == 0 && m->u.auth.name[0]) { snprintf(s_peer_name, sizeof(s_peer_name), "%s", m->u.auth.name); }
        if (m->u.auth.status == 0) (void)settings_store_remember_device(addr, s_peer_name);
        xSemaphoreGive(s_lock);
        cJSON *d = cJSON_CreateObject(); cJSON_AddStringToObject(d, "address", addr);
        cJSON_AddBoolToObject(d, "success", m->u.auth.status == 0);
        cJSON_AddNumberToObject(d, "status", m->u.auth.status);
        cJSON_AddStringToObject(d, "name", m->u.auth.name[0] ? m->u.auth.name : s_peer_name);
        protocol_emit_event("bt_auth", d); *should_emit_state = true; return false;
    }
    if (m->type == BT_MSG_GAP_PAIRING) {
        const char *kind = m->u.pairing.kind == 1 ? "confirm_accepted" : m->u.pairing.kind == 2 ? "pin_0000" : m->u.pairing.kind == 3 ? "passkey_notify" : "passkey_requested";
        cJSON *d = cJSON_CreateObject(); cJSON_AddStringToObject(d, "kind", kind); cJSON_AddNumberToObject(d, "value", m->u.pairing.num);
        protocol_emit_event("bt_pairing", d); return false;
    }
    if (m->type == BT_MSG_A2D_CONN) {
        bool notify_lost = false, need_name = false, link_end = false, reconnect = false, try_pref = false;
        xSemaphoreTake(s_lock, portMAX_DELAY);
        memcpy(s_peer_bda, m->u.a2d_conn.bda, 6);
        format_bda(s_peer_bda, s_peer_address);
        switch (m->u.a2d_conn.state) {
        case ESP_A2D_CONNECTION_STATE_CONNECTING: s_conn_state = BT_CONN_CONNECTING; break;
        case ESP_A2D_CONNECTION_STATE_CONNECTED:
            s_conn_state = BT_CONN_CONNECTED; s_conn_hdl = m->u.a2d_conn.conn_hdl; s_media_mtu = m->u.a2d_conn.mtu;
            a2dp_codec_on_connected(m->u.a2d_conn.conn_hdl, m->u.a2d_conn.mtu);
            need_name = (s_peer_name[0] == '\0');
            recompute_codec_ready_locked(); try_pref = true; break;
        case ESP_A2D_CONNECTION_STATE_DISCONNECTING: s_conn_state = BT_CONN_DISCONNECTING; break;
        case ESP_A2D_CONNECTION_STATE_DISCONNECTED:
            /* App-initiated disconnect passes through DISCONNECTING; notify in
             * both cases so audio_player clears s_stream_requested (otherwise a
             * reconnect + play would never request the A2DP stream again). */
            notify_lost = (s_conn_state == BT_CONN_CONNECTED || s_conn_state == BT_CONN_DISCONNECTING);
            link_end = true;
            if (s_codec_switch_pending) {
                bt_codec_t next = s_pending_codec;
                s_codec_switch_pending = false;
                a2dp_codec_set_wanted(next);
                reconnect = true;
            }
            s_conn_state = BT_CONN_DISCONNECTED; s_codec_ready = false; s_pref_ok = false; s_cfg_good = false;
            s_media_state = MEDIA_IDLE; s_audio_active = false; s_conn_hdl = 0; s_media_mtu = 0;
            s_last_disc_reason = m->u.a2d_conn.reason;
            s_caps_ready = false; s_pref_requested = false;
            atomic_store(&s_desired_stream, false); s_retry_cmd = 0;
            a2dp_codec_on_disconnected();
            if (reconnect) s_conn_state = BT_CONN_CONNECTING;
            break;
        default: break;
        }
        xSemaphoreGive(s_lock);
        *should_emit_state = true; *should_emit_stream = true;
        if (link_end) a2dp_codec_stream_stop();
        if (need_name) (void)esp_bt_gap_read_remote_name(m->u.a2d_conn.bda);
        if (notify_lost) audio_player_notify_bt_disconnected();
        if (try_pref) apply_preferred_codec();
        if (reconnect) {
            atomic_store(&s_peer_caps_mask, 0);
            esp_err_t err = esp_a2d_source_connect(m->u.a2d_conn.bda);
            if (err != ESP_OK) {
                xSemaphoreTake(s_lock, portMAX_DELAY);
                s_conn_state = BT_CONN_DISCONNECTED; s_codec_ready = false; s_pref_ok = false; s_cfg_good = false;
                xSemaphoreGive(s_lock);
                emit_bt_error("codec_switch_reconnect_failed");
            }
        }
        return false;
    }
    if (m->type == BT_MSG_A2D_MCC) {
        esp_a2d_mcc_t mcc = m->u.mcc.mcc;
        if (m->u.mcc.kind == MCC_KIND_SNK_CAPS) {
            esp_a2d_mcc_t pref; memset(&pref, 0, sizeof(pref));
            esp_err_t br = a2dp_codec_build_pref(&mcc, &pref);
            if (br == ESP_OK) {
                bool try_now = false;
                xSemaphoreTake(s_lock, portMAX_DELAY);
                s_caps_wanted = mcc; s_caps_ready = true;
                try_now = (s_conn_state == BT_CONN_CONNECTED);
                xSemaphoreGive(s_lock);
                if (try_now) apply_preferred_codec();
            } else if (br == ESP_ERR_NOT_SUPPORTED) {
                ESP_LOGW(TAG, "sink capability for wanted %s does not contain a supported config", bt_codec_name(a2dp_codec_get_wanted()));
                emit_bt_error("codec_unsupported");
            }
            return false;
        }
        bool good = a2dp_codec_accept_cfg(&mcc);
        xSemaphoreTake(s_lock, portMAX_DELAY);
        s_cfg_good = good;
        if (!good && s_conn_state == BT_CONN_CONNECTED) { s_fallback_pending = true; s_fallback_at_ms = now_ms() + 100; }
        else if (good) s_fallback_pending = false;
        recompute_codec_ready_locked(); xSemaphoreGive(s_lock);
        if (!good) ESP_LOGI(TAG, "A2DP audio config is not the wanted codec or is unsupported; codec_ready stays false");
        *should_emit_state = true; return false;
    }
    if (m->type == BT_MSG_A2D_PREF) {
        xSemaphoreTake(s_lock, portMAX_DELAY);
        s_pref_requested = false;
        s_pref_ok = (m->u.pref.status == ESP_BT_STATUS_SUCCESS);
        if (!s_pref_ok && s_conn_state == BT_CONN_CONNECTED) { s_fallback_pending = true; s_fallback_at_ms = now_ms() + 100; }
        else if (s_pref_ok) s_fallback_pending = false;
        recompute_codec_ready_locked(); xSemaphoreGive(s_lock);
        ESP_LOGI(TAG, "pref codec result: %" PRId32, m->u.pref.status);
        if (m->u.pref.status != ESP_BT_STATUS_SUCCESS) emit_bt_error("pref_codec_rejected");
        *should_emit_state = true; return false;
    }
    if (m->type == BT_MSG_A2D_AUDIO) {
        bool issue_stop = false, start_tx = false, stop_tx = false;
        xSemaphoreTake(s_lock, portMAX_DELAY);
        if (m->u.a2d_audio.state == ESP_A2D_AUDIO_STATE_STARTED) {
            s_audio_active = true; if (s_media_state == MEDIA_STARTING || s_media_state == MEDIA_STREAMING) s_media_state = MEDIA_STREAMING;
            if (!atomic_load(&s_desired_stream) && s_media_state != MEDIA_STOPPING) { s_media_state = MEDIA_STOPPING; issue_stop = true; }
            else if (atomic_load(&s_desired_stream) && s_media_state != MEDIA_STOPPING && s_codec_ready) start_tx = true;
        } else {
            s_audio_active = false; if (s_media_state == MEDIA_STOPPING) s_media_state = MEDIA_IDLE; stop_tx = true;
        }
        xSemaphoreGive(s_lock);
        *should_emit_stream = true;
        if (stop_tx) a2dp_codec_stream_stop();
        if (start_tx) a2dp_codec_stream_start();
        if (issue_stop) { esp_err_t e = issue_media_ctrl(ESP_A2D_MEDIA_CTRL_SUSPEND); if (e != ESP_OK) { xSemaphoreTake(s_lock, portMAX_DELAY); s_media_state = MEDIA_IDLE; xSemaphoreGive(s_lock); emit_bt_error("a2dp_media_failed"); } }
        return false;
    }
    if (m->type == BT_MSG_A2D_ACK) {
        uint8_t cmd = m->u.ack.cmd, status = m->u.ack.status;
        if (status == ESP_A2D_MEDIA_CTRL_ACK_BUSY) {
            xSemaphoreTake(s_lock, portMAX_DELAY); s_retry_cmd = cmd; s_retry_at_ms = now_ms() + 60; xSemaphoreGive(s_lock); return false;
        }
        s_retry_cmd = 0;
        uint8_t action = 0; bool action_set = false; bool failed = false; bool stop_tx = false; bool start_tx = false;
        xSemaphoreTake(s_lock, portMAX_DELAY);
        if (cmd == ESP_A2D_MEDIA_CTRL_CHECK_SRC_RDY) {
            if (status == ESP_A2D_MEDIA_CTRL_ACK_SUCCESS) {
                if (atomic_load(&s_desired_stream) && s_conn_state == BT_CONN_CONNECTED) { s_media_state = MEDIA_STARTING; action = ESP_A2D_MEDIA_CTRL_START; action_set = true; }
                else { s_media_state = MEDIA_IDLE; }
            } else { s_media_state = MEDIA_IDLE; atomic_store(&s_desired_stream, false); failed = true; }
        } else if (cmd == ESP_A2D_MEDIA_CTRL_START) {
            if (status == ESP_A2D_MEDIA_CTRL_ACK_SUCCESS) {
                s_media_state = MEDIA_STREAMING;
                if (!atomic_load(&s_desired_stream)) { s_media_state = MEDIA_STOPPING; action = ESP_A2D_MEDIA_CTRL_SUSPEND; action_set = true; }
                else if (s_audio_active && s_codec_ready) start_tx = true;
            } else { s_media_state = MEDIA_IDLE; atomic_store(&s_desired_stream, false); failed = true; }
        } else if (cmd == ESP_A2D_MEDIA_CTRL_SUSPEND) {
            s_media_state = MEDIA_IDLE; s_audio_active = false; stop_tx = true;
            if (status != ESP_A2D_MEDIA_CTRL_ACK_SUCCESS) failed = true;
        }
        xSemaphoreGive(s_lock);
        *should_emit_stream = true;
        if (stop_tx) a2dp_codec_stream_stop();
        if (start_tx) a2dp_codec_stream_start();
        if (failed) emit_bt_error("a2dp_media_failed");
        if (action_set) { esp_err_t e = issue_media_ctrl(action); if (e != ESP_OK) { xSemaphoreTake(s_lock, portMAX_DELAY); s_media_state = MEDIA_IDLE; atomic_store(&s_desired_stream, false); xSemaphoreGive(s_lock); emit_bt_error("a2dp_media_failed"); } }
        return false;
    }
    return false;
}

static void reconcile_stream(void)
{
    uint8_t action = 0; bool action_set = false;
    bool want = atomic_load(&s_desired_stream);
    xSemaphoreTake(s_lock, portMAX_DELAY);
    if (s_conn_state == BT_CONN_CONNECTED && s_codec_ready) {
        if (want && s_media_state == MEDIA_IDLE && !s_audio_active) {
            s_media_state = MEDIA_CHECKING; action = ESP_A2D_MEDIA_CTRL_CHECK_SRC_RDY; action_set = true;
        } else if (!want && (s_media_state == MEDIA_STREAMING || (s_media_state == MEDIA_IDLE && s_audio_active))) {
            s_media_state = MEDIA_STOPPING; action = ESP_A2D_MEDIA_CTRL_SUSPEND; action_set = true;
        }
    }
    xSemaphoreGive(s_lock);
    if (action_set) {
        esp_err_t e = issue_media_ctrl(action);
        if (e != ESP_OK) { xSemaphoreTake(s_lock, portMAX_DELAY); s_media_state = MEDIA_IDLE; atomic_store(&s_desired_stream, false); xSemaphoreGive(s_lock); emit_bt_error("a2dp_media_failed"); }
        emit_stream_event();
    }
}

static void bt_mgr_task(void *arg)
{
    (void)arg;
    for (;;) {
        bt_msg_t m; bool es = false, est = false;
        if (xQueueReceive(s_msg_q, &m, pdMS_TO_TICKS(20)) == pdTRUE) {
            handle_msg(&m, &es, &est);
            if (es) emit_bt_state_event();
            if (est) emit_stream_event();
        }
        uint8_t retry = 0;
        xSemaphoreTake(s_lock, portMAX_DELAY);
        if (s_retry_cmd != 0 && now_ms() >= s_retry_at_ms) { retry = s_retry_cmd; s_retry_cmd = 0; }
        xSemaphoreGive(s_lock);
        if (retry != 0) { esp_err_t e = issue_media_ctrl(retry); if (e != ESP_OK) { xSemaphoreTake(s_lock, portMAX_DELAY); s_media_state = MEDIA_IDLE; atomic_store(&s_desired_stream, false); xSemaphoreGive(s_lock); emit_bt_error("a2dp_media_failed"); } }
        /* Delayed automatic codec fallback: wait until sink capability reports settle. */
        bool do_fallback = false;
        int64_t caps_last = atomic_load(&s_caps_last_ms);
        xSemaphoreTake(s_lock, portMAX_DELAY);
        if (s_fallback_pending && s_conn_state == BT_CONN_CONNECTED && now_ms() >= s_fallback_at_ms &&
            (now_ms() - caps_last) >= 200) {
            do_fallback = true;
        }
        xSemaphoreGive(s_lock);
        if (do_fallback) (void)try_auto_fallback("peer_lacks_codec");
        reconcile_stream();
    }
}

static esp_err_t fail_init(const char *code, esp_err_t err)
{
    snprintf(s_init_error, sizeof(s_init_error), "%s", code);
    ESP_LOGE(TAG, "Bluetooth init failed: %s (%s)", code, esp_err_to_name(err));
    return err;
}

esp_err_t bt_audio_init(void)
{
    s_lock = xSemaphoreCreateMutex();
    s_msg_q = xQueueCreate(24, sizeof(bt_msg_t));
    if (s_lock == NULL || s_msg_q == NULL) return ESP_ERR_NO_MEM;
    /* Keep Bluetooth management off the core-1 encoder (PIE) core. */
    if (xTaskCreatePinnedToCore(bt_mgr_task, "bt_mgr", APP_BT_TASK_STACK, NULL, APP_BT_TASK_PRIO, &s_task, 0) != pdPASS) return ESP_ERR_NO_MEM;
    esp_err_t ret = a2dp_codec_init(); if (ret != ESP_OK) return fail_init("a2dp_codec_init_failed", ret);

    ret = esp_bt_controller_mem_release(ESP_BT_MODE_BLE);
    if (ret != ESP_OK && ret != ESP_ERR_INVALID_STATE) return fail_init("release_ble_failed", ret);
    esp_bt_controller_config_t bt_cfg = BT_CONTROLLER_INIT_CONFIG_DEFAULT();
    ret = esp_bt_controller_init(&bt_cfg); if (ret != ESP_OK) return fail_init("controller_init_failed", ret);
    ret = esp_bt_controller_enable(ESP_BT_MODE_CLASSIC_BT); if (ret != ESP_OK) return fail_init("controller_enable_failed", ret);
    esp_bluedroid_config_t bd_cfg = BT_BLUEDROID_INIT_CONFIG_DEFAULT();
    ret = esp_bluedroid_init_with_cfg(&bd_cfg); if (ret != ESP_OK) return fail_init("bluedroid_init_failed", ret);
    ret = esp_bluedroid_enable(); if (ret != ESP_OK) return fail_init("bluedroid_enable_failed", ret);

    esp_bt_io_cap_t iocap = ESP_BT_IO_CAP_NONE;
    esp_bt_gap_set_security_param(ESP_BT_SP_IOCAP_MODE, &iocap, sizeof(iocap));
    esp_bt_pin_code_t pin; memset(pin, 0, sizeof(pin)); memcpy(pin, "0000", 4);
    esp_bt_gap_set_pin(ESP_BT_PIN_TYPE_FIXED, 4, pin);
    esp_bt_gap_set_device_name("ESP32S31-Music");
    esp_bt_gap_register_callback(gap_callback);
    /* AVRCP Target: headset display metadata + absolute volume sync. */
    ret = esp_avrc_tg_register_callback(avrc_tg_callback); if (ret != ESP_OK) return fail_init("avrc_tg_register_failed", ret);
    ret = esp_avrc_tg_init(); if (ret != ESP_OK) return fail_init("avrc_tg_init_failed", ret);
    {
        esp_avrc_rn_evt_cap_mask_t evt_set = {0};
        esp_avrc_rn_evt_bit_mask_operation(ESP_AVRC_BIT_MASK_OP_SET, &evt_set, ESP_AVRC_RN_VOLUME_CHANGE);
        esp_err_t e2 = esp_avrc_tg_set_rn_evt_cap(&evt_set);
        if (e2 != ESP_OK) ESP_LOGW(TAG, "avrc tg set rn cap: %s", esp_err_to_name(e2));
    }
    {
        /* The TG passthrough 'supported command' mask defaults to all-zero.
         * bta_av_rc_msg() -> bta_av_op_supported() then replies NOT_IMPL to
         * every remote key and never emits ESP_AVRC_TG_PASSTHROUGH_CMD_EVT.
         * Mark the keys we handle (incl. VOL_UP/DOWN for AVRCP 1.3 headsets). */
        esp_avrc_psth_bit_mask_t psth = {0};
        esp_avrc_psth_bit_mask_operation(ESP_AVRC_BIT_MASK_OP_SET, &psth, ESP_AVRC_PT_CMD_PLAY);
        esp_avrc_psth_bit_mask_operation(ESP_AVRC_BIT_MASK_OP_SET, &psth, ESP_AVRC_PT_CMD_PAUSE);
        esp_avrc_psth_bit_mask_operation(ESP_AVRC_BIT_MASK_OP_SET, &psth, ESP_AVRC_PT_CMD_STOP);
        esp_avrc_psth_bit_mask_operation(ESP_AVRC_BIT_MASK_OP_SET, &psth, ESP_AVRC_PT_CMD_FORWARD);
        esp_avrc_psth_bit_mask_operation(ESP_AVRC_BIT_MASK_OP_SET, &psth, ESP_AVRC_PT_CMD_BACKWARD);
        esp_avrc_psth_bit_mask_operation(ESP_AVRC_BIT_MASK_OP_SET, &psth, ESP_AVRC_PT_CMD_VOL_UP);
        esp_avrc_psth_bit_mask_operation(ESP_AVRC_BIT_MASK_OP_SET, &psth, ESP_AVRC_PT_CMD_VOL_DOWN);
        esp_err_t e3 = esp_avrc_tg_set_psth_cmd_filter(ESP_AVRC_PSTH_FILTER_SUPPORTED_CMD, &psth);
        if (e3 != ESP_OK) ESP_LOGW(TAG, "avrc tg set psth filter: %s", esp_err_to_name(e3));
    }
    /* AVRCP Controller role: phone-style absolute volume (we set the sink volume,
     * and get notified when it changes). */
    ret = esp_avrc_ct_register_callback(avrc_ct_callback); if (ret != ESP_OK) return fail_init("avrc_ct_register_failed", ret);
    ret = esp_avrc_ct_init(); if (ret != ESP_OK) return fail_init("avrc_ct_init_failed", ret);
    ret = esp_a2d_register_callback(a2d_callback); if (ret != ESP_OK) return fail_init("a2dp_register_failed", ret);
    ret = esp_a2d_source_init(); if (ret != ESP_OK) return fail_init("a2dp_source_init_failed", ret);
    /* Restore user-saved preferred codec (default LHDC). Must be applied before
     * SEP registration so SEID0 gets the preferred codec. */
    {
        bt_codec_t saved = saved_preferred_codec();
        a2dp_codec_set_wanted(saved);
    }
    ret = a2dp_codec_register_seps(); if (ret != ESP_OK) return fail_init("a2dp_codec_sep_failed", ret);
    esp_bt_gap_set_scan_mode(ESP_BT_CONNECTABLE, ESP_BT_NON_DISCOVERABLE);

    const uint8_t *local = esp_bt_dev_get_address();
    xSemaphoreTake(s_lock, portMAX_DELAY);
    if (local) format_bda(local, s_local_address);
    s_initialized = true; s_init_error[0] = '\0';
    xSemaphoreGive(s_lock);
    ESP_LOGI(TAG, "A2DP source ready at %s", s_local_address);
    emit_bt_state_event();
    return ESP_OK;
}

esp_err_t bt_audio_start_scan(int seconds)
{
    bt_audio_status_t st; bt_audio_get_status(&st);
    if (!st.initialized || st.scanning || st.conn_state != BT_CONN_DISCONNECTED) return ESP_ERR_INVALID_STATE;
    if (seconds < 3) seconds = 3;
    if (seconds > 20) seconds = 20;
    bt_msg_t m; memset(&m, 0, sizeof(m)); m.type = BT_MSG_SCAN; m.u.scan.seconds = (uint32_t)seconds;
    return xQueueSend(s_msg_q, &m, 0) == pdTRUE ? ESP_OK : ESP_ERR_TIMEOUT;
}

esp_err_t bt_audio_stop_scan(void)
{
    bt_audio_status_t st; bt_audio_get_status(&st);
    if (!st.initialized || !st.scanning) return ESP_ERR_INVALID_STATE;
    bt_msg_t m; memset(&m, 0, sizeof(m)); m.type = BT_MSG_SCAN_STOP;
    return xQueueSend(s_msg_q, &m, 0) == pdTRUE ? ESP_OK : ESP_ERR_TIMEOUT;
}

esp_err_t bt_audio_connect(const char *address, const char *name)
{
    bt_audio_status_t st; bt_audio_get_status(&st);
    if (!st.initialized || st.conn_state != BT_CONN_DISCONNECTED) return ESP_ERR_INVALID_STATE;
    bt_msg_t m; memset(&m, 0, sizeof(m)); m.type = BT_MSG_CONNECT;
    if (!parse_bda(address, m.u.connect.bda)) return ESP_ERR_INVALID_ARG;
    if (name != NULL) snprintf(m.u.connect.name, sizeof(m.u.connect.name), "%s", name);
    return xQueueSend(s_msg_q, &m, 0) == pdTRUE ? ESP_OK : ESP_ERR_TIMEOUT;
}

esp_err_t bt_audio_disconnect(void)
{
    bt_audio_status_t st; bt_audio_get_status(&st);
    if (!st.initialized || (st.conn_state != BT_CONN_CONNECTED && st.conn_state != BT_CONN_CONNECTING)) return ESP_ERR_INVALID_STATE;
    bt_msg_t m; memset(&m, 0, sizeof(m)); m.type = BT_MSG_DISCONNECT;
    return xQueueSend(s_msg_q, &m, 0) == pdTRUE ? ESP_OK : ESP_ERR_TIMEOUT;
}

esp_err_t bt_audio_set_codec(const char *name)
{
    bt_codec_t codec;
    if (!bt_codec_parse(name, &codec)) return ESP_ERR_INVALID_ARG;
    bt_audio_status_t st; bt_audio_get_status(&st);
    if (!st.initialized) return ESP_ERR_INVALID_STATE;
    if (st.conn_state == BT_CONN_CONNECTING || st.conn_state == BT_CONN_DISCONNECTING) return ESP_ERR_INVALID_STATE;
    if (st.conn_state == BT_CONN_CONNECTED && st.stream_requested) audio_player_stop();
    /* Remember the user's preferred codec across reboots. */
    (void)settings_store_set_codec(name);
    bt_msg_t m; memset(&m, 0, sizeof(m)); m.type = BT_MSG_SET_CODEC; m.u.set_codec.codec = (uint8_t)codec;
    return xQueueSend(s_msg_q, &m, 0) == pdTRUE ? ESP_OK : ESP_ERR_TIMEOUT;
}

void bt_audio_request_stream(bool enable)
{
    if (s_msg_q == NULL) return;
    atomic_store(&s_desired_stream, enable);
    bt_msg_t m; memset(&m, 0, sizeof(m)); m.type = BT_MSG_RECONCILE;
    (void)xQueueSend(s_msg_q, &m, 0);
}

void bt_audio_notify_local_volume(int volume)
{
    if (s_msg_q == NULL) return;
    bt_msg_t m; memset(&m, 0, sizeof(m));
    m.type = BT_MSG_AVRC_VOL_LOCAL;
    m.u.avrc_vol.volume = (uint8_t)(volume < 0 ? 0 : (volume > 100 ? 100 : volume));
    (void)xQueueSend(s_msg_q, &m, 0);
}

void bt_audio_avrc_update(const char *title, uint32_t duration_ms, uint32_t position_ms, int state)
{
    if (s_msg_q == NULL) return;
    bt_msg_t m; memset(&m, 0, sizeof(m));
    m.type = BT_MSG_AVRC_META;
    snprintf(m.u.avrc_meta.title, sizeof(m.u.avrc_meta.title), "%s", title ? title : "");
    m.u.avrc_meta.duration_ms = duration_ms;
    m.u.avrc_meta.position_ms = position_ms;
    m.u.avrc_meta.state = (uint8_t)state;
    (void)xQueueSend(s_msg_q, &m, 0);
}

void bt_audio_avrc_update_position(uint32_t position_ms, int state)
{
    if (s_msg_q == NULL) return;
    bt_msg_t m; memset(&m, 0, sizeof(m));
    m.type = BT_MSG_AVRC_POS;
    m.u.avrc_pos.position_ms = position_ms;
    m.u.avrc_pos.state = (uint8_t)state;
    (void)xQueueSend(s_msg_q, &m, 0);
}

bool bt_audio_is_stream_ready(void)
{
    bt_audio_status_t st; bt_audio_get_status(&st);
    return st.initialized && st.conn_state == BT_CONN_CONNECTED && st.codec_ready;
}
