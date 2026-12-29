#pragma once
#include <stdbool.h>
#include <stdint.h>
#include "esp_err.h"
#include "esp_a2dp_api.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef enum {
    BT_CODEC_SBC = 0,
    BT_CODEC_AAC = 1,
    BT_CODEC_LHDC = 2,
    BT_CODEC_COUNT
} bt_codec_t;

typedef struct {
    bool cfg_valid;
    uint32_t bytes_supplied;
    uint32_t underruns;
    uint32_t packets_sent;
    uint32_t send_errors;
    int32_t debug_stage;
    int32_t open_error;
    int32_t enc_in_sz;
    int32_t enc_out_sz;
    uint32_t enc_us_avg;
    uint32_t enc_us_max;
    int32_t tx_core;
    uint32_t send_us_avg;
    uint32_t send_us_max;
    uint32_t enc_frames;
    char active_codec[8];
    uint32_t sample_rate;
    uint32_t channels;
    uint32_t bitrate;
    uint32_t sbc_bitpool;
} a2dp_codec_status_t;

const char *bt_codec_name(bt_codec_t codec);
bool bt_codec_parse(const char *name, bt_codec_t *out);

/* Called once before the A2DP source is initialised. */
esp_err_t a2dp_codec_init(void);
/* Called after esp_a2d_source_init(): registers SBC, AAC and LHDC-V5 SEPs. */
esp_err_t a2dp_codec_register_seps(void);

void a2dp_codec_set_wanted(bt_codec_t codec);
bt_codec_t a2dp_codec_get_wanted(void);
/* Build a single-valued preferred configuration from the sink capability. */
esp_err_t a2dp_codec_build_pref(const esp_a2d_mcc_t *caps, esp_a2d_mcc_t *pref);
/* Validate and remember the negotiated A2D_AUDIO_CFG_EVT codec config. */
bool a2dp_codec_accept_cfg(const esp_a2d_mcc_t *cfg);
void a2dp_codec_clear_cfg(void);

void a2dp_codec_on_connected(uint16_t conn_hdl, uint16_t mtu);
void a2dp_codec_on_disconnected(void);
void a2dp_codec_stream_start(void);
void a2dp_codec_stream_stop(void);
void a2dp_codec_get_status(a2dp_codec_status_t *out);

#ifdef __cplusplus
}
#endif
