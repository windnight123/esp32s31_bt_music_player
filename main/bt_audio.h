#pragma once
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "esp_err.h"
#include "board_config.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef enum {
    BT_CONN_DISCONNECTED = 0,
    BT_CONN_CONNECTING,
    BT_CONN_CONNECTED,
    BT_CONN_DISCONNECTING,
} bt_conn_state_t;

typedef struct {
    char address[18];
    char name[128];
    uint32_t cod;
    int rssi;
    bool audio;
    bool has_name;
} bt_device_info_t;

typedef struct {
    bool initialized;
    char init_error[48];
    bt_conn_state_t conn_state;
    bool scanning;
    bool codec_ready;
    char local_address[18];
    char peer_address[18];
    char peer_name[128];
    bool stream_requested;
    bool audio_active;
    char media_state[16];
    uint32_t underruns;
    uint64_t bytes_supplied;
    uint32_t media_mtu;
    int sbc_sample_rate;
    int sbc_channels;
    int sbc_bitpool_max;
    char selected_codec[8];
    char active_codec[8];
    uint32_t codec_sample_rate;
    uint32_t codec_channels;
    uint32_t codec_bitrate;
    uint32_t codec_packets;
    uint32_t codec_send_errors;
    int32_t codec_debug_stage;
    int32_t codec_open_error;
    int32_t enc_in_sz;
    int32_t enc_out_sz;
    uint32_t enc_us_avg;
    uint32_t enc_us_max;
    int32_t tx_core;
    uint32_t send_us_avg;
    uint32_t send_us_max;
    uint32_t enc_frames;
    uint32_t peer_caps_mask;
    uint32_t sep_reg_ok_mask;
    int32_t last_sep_reg_fail;
    int last_disc_reason;
    bool auto_fallback_active;
    bool cfg_valid;
    char fallback_from[8];
    char fallback_to[8];
} bt_audio_status_t;

esp_err_t bt_audio_init(void);
esp_err_t bt_audio_start_scan(int seconds);
esp_err_t bt_audio_stop_scan(void);
esp_err_t bt_audio_connect(const char *address, const char *name);
esp_err_t bt_audio_disconnect(void);
esp_err_t bt_audio_set_codec(const char *name);
void bt_audio_request_stream(bool enable);
bool bt_audio_is_stream_ready(void);
void bt_audio_get_status(bt_audio_status_t *out);
/* AVRCP TG: notify a locally changed volume (0..100) and now-playing metadata. */
void bt_audio_notify_local_volume(int volume);
void bt_audio_avrc_update(const char *title, uint32_t duration_ms, uint32_t position_ms, int state);
void bt_audio_avrc_update_position(uint32_t position_ms, int state);
size_t bt_audio_get_devices(bt_device_info_t *out, size_t max_devices);
const char *bt_audio_conn_state_name(bt_conn_state_t state);

#ifdef __cplusplus
}
#endif
