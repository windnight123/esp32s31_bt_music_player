#include "protocol.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/semphr.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_system.h"
#include "esp_timer.h"
#include "esp_idf_version.h"
#include "esp_private/esp_clk.h"
#include "driver/gpio.h"
#include "driver/usb_serial_jtag.h"
#include "driver/usb_serial_jtag_vfs.h"
#include "board_config.h"
#include "audio_player.h"
#include "bt_audio.h"
#include "music_library.h"
#include "status_led.h"
#include "display_port.h"
#include "player_ui.h"

static const char *TAG = "protocol";
static SemaphoreHandle_t s_tx_lock;
static bool s_driver_ready;
static bool s_started;
/* Delta-status cache: serialized dynamic top-level objects of the last reply. */
#define STATUS_PART_COUNT 5
static const char *const k_status_parts[STATUS_PART_COUNT] = {"storage", "playback", "bt", "led", "display"};
static char *s_status_parts[STATUS_PART_COUNT];
static uint32_t s_status_rev;
/* Batch response capture: while set, respond_ok/respond_error append here. */
static cJSON *s_batch_results;
static bool s_batch_mode;


static void *json_psram_malloc(size_t sz)
{
    void *p = heap_caps_malloc(sz, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (p == NULL) p = heap_caps_malloc(sz, MALLOC_CAP_8BIT);
    return p;
}
static void json_psram_free(void *p) { heap_caps_free(p); }

esp_err_t protocol_init(void)
{
    cJSON_Hooks hooks = { .malloc_fn = json_psram_malloc, .free_fn = json_psram_free };
    cJSON_InitHooks(&hooks);
    s_tx_lock = xSemaphoreCreateMutex();
    if (s_tx_lock == NULL) return ESP_ERR_NO_MEM;
    usb_serial_jtag_driver_config_t cfg = {
        .rx_buffer_size = APP_USB_RX_BUFFER_BYTES,
        .tx_buffer_size = APP_USB_TX_BUFFER_BYTES,
    };
    esp_err_t err = usb_serial_jtag_driver_install(&cfg);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "usb_serial_jtag_driver_install failed: %s", esp_err_to_name(err));
        return err;
    }
    /* Log console output may share this USB Serial/JTAG driver (debug builds). */
    usb_serial_jtag_vfs_use_driver();
    s_driver_ready = true;
    return ESP_OK;
}

bool protocol_is_ready(void) { return s_driver_ready && s_started; }

static void send_json(cJSON *root)
{
    if (root == NULL) return;
    char *line = cJSON_PrintUnformatted(root);
    cJSON_Delete(root);
    if (line == NULL || !s_driver_ready || s_tx_lock == NULL) { if (line) cJSON_free(line); return; }
    size_t len = strlen(line);
    xSemaphoreTake(s_tx_lock, portMAX_DELAY);
    size_t off = 0;
    while (off < len) {
        size_t chunk = len - off; if (chunk > 2048) chunk = 2048;
        int written = usb_serial_jtag_write_bytes(line + off, chunk, pdMS_TO_TICKS(1000));
        if (written <= 0) break;
        off += (size_t)written;
    }
    const char nl = '\n';
    (void)usb_serial_jtag_write_bytes(&nl, 1, pdMS_TO_TICKS(1000));
    xSemaphoreGive(s_tx_lock);
    cJSON_free(line);
}

void protocol_emit_event(const char *event, cJSON *data)
{
    cJSON *root = cJSON_CreateObject();
    if (root == NULL) { if (data) cJSON_Delete(data); return; }
    cJSON_AddStringToObject(root, "event", event);
    cJSON_AddItemToObject(root, "data", data != NULL ? data : cJSON_CreateObject());
    send_json(root);
}

static void respond_error(cJSON *id, const char *code, const char *message)
{
    if (s_batch_mode && s_batch_results != NULL) {
        cJSON *o = cJSON_CreateObject();
        cJSON_AddBoolToObject(o, "ok", false);
        cJSON_AddStringToObject(o, "error", code);
        if (message != NULL) cJSON_AddStringToObject(o, "message", message);
        cJSON_AddItemToArray(s_batch_results, o);
        return;
    }
    cJSON *root = cJSON_CreateObject();
    cJSON_AddItemToObject(root, "id", id ? cJSON_Duplicate(id, true) : cJSON_CreateNull());
    cJSON_AddBoolToObject(root, "ok", false);
    cJSON_AddStringToObject(root, "error", code);
    if (message != NULL) cJSON_AddStringToObject(root, "message", message);
    send_json(root);
}

static void respond_ok(cJSON *id, cJSON *data)
{
    if (s_batch_mode && s_batch_results != NULL) {
        cJSON *o = cJSON_CreateObject();
        cJSON_AddBoolToObject(o, "ok", true);
        cJSON_AddItemToObject(o, "data", data != NULL ? data : cJSON_CreateObject());
        cJSON_AddItemToArray(s_batch_results, o);
        return;
    }
    cJSON *root = cJSON_CreateObject();
    cJSON_AddItemToObject(root, "id", id ? cJSON_Duplicate(id, true) : cJSON_CreateNull());
    cJSON_AddBoolToObject(root, "ok", true);
    cJSON_AddItemToObject(root, "data", data != NULL ? data : cJSON_CreateObject());
    send_json(root);
}

static cJSON *storage_json(void)
{
    music_library_status_t st; music_library_get_status(&st);
    cJSON *o = cJSON_CreateObject();
    cJSON_AddBoolToObject(o, "mounted", st.mounted);
    cJSON_AddNumberToObject(o, "track_count", (double)st.track_count);
    cJSON_AddNumberToObject(o, "total_bytes", (double)st.total_bytes);
    cJSON_AddNumberToObject(o, "free_bytes", (double)st.free_bytes);
    cJSON_AddNumberToObject(o, "mount_khz", st.mount_khz);
    cJSON_AddStringToObject(o, "error_code", st.error_code);
    return o;
}

static cJSON *playback_json(void)
{
    audio_player_status_t st; audio_player_get_status(&st);
    cJSON *o = cJSON_CreateObject();
    cJSON_AddStringToObject(o, "state", audio_player_state_name(st.state));
    cJSON_AddNumberToObject(o, "track_index", st.track_index);
    cJSON_AddStringToObject(o, "title", st.title);
    cJSON_AddStringToObject(o, "path", st.path);
    cJSON_AddStringToObject(o, "format", st.format);
    cJSON_AddNumberToObject(o, "sample_rate", st.sample_rate);
    cJSON_AddNumberToObject(o, "channels", st.channels);
    cJSON_AddNumberToObject(o, "volume", st.volume);
    cJSON_AddNumberToObject(o, "buffer_bytes", (double)st.buffer_bytes);
    cJSON_AddNumberToObject(o, "buffer_capacity", (double)st.buffer_capacity);
    cJSON_AddNumberToObject(o, "prebuffer_bytes", (double)st.prebuffer_bytes);
    cJSON_AddNumberToObject(o, "decoded_frames", (double)st.decoded_frames);
    cJSON_AddNumberToObject(o, "position_ms", st.position_ms);
    cJSON_AddNumberToObject(o, "duration_ms", st.duration_ms);
    cJSON_AddStringToObject(o, "last_error", st.last_error);
    return o;
}

static cJSON *led_json(void)
{
    status_led_status_t st; status_led_get_status(&st);
    cJSON *o = cJSON_CreateObject();
    cJSON_AddBoolToObject(o, "initialized", st.initialized);
    cJSON_AddBoolToObject(o, "sd_mounted", st.sd_mounted);
    cJSON_AddBoolToObject(o, "bt_connected", st.bt_connected);
    cJSON_AddBoolToObject(o, "playing", st.playing);
    cJSON_AddBoolToObject(o, "lit", st.lit);
    cJSON_AddStringToObject(o, "color", st.color);
    cJSON_AddStringToObject(o, "pattern", st.pattern);
    cJSON_AddNumberToObject(o, "tx_errors", st.tx_errors);
    return o;
}

static cJSON *display_json(void)
{
    display_port_status_t st; display_port_get_status(&st);
    cJSON *o = cJSON_CreateObject();
    cJSON_AddBoolToObject(o, "initialized", st.initialized);
    cJSON_AddBoolToObject(o, "touch_ready", st.touch_ready);
    cJSON_AddBoolToObject(o, "touch_probed", st.touch_probed);
    cJSON_AddNumberToObject(o, "touch_irq_count", (double)st.touch_irq_count);
    cJSON_AddBoolToObject(o, "backlight_on", st.backlight_on);
    cJSON_AddNumberToObject(o, "touch_chip_id", st.touch_chip_id);
    cJSON_AddNumberToObject(o, "flush_count", (double)st.flush_count);
    cJSON_AddNumberToObject(o, "flush_errors", (double)st.flush_errors);
    cJSON_AddNumberToObject(o, "lv_timer_max_ms", (double)st.lv_timer_max_ms);
    cJSON_AddNumberToObject(o, "timer_calls", (double)st.timer_calls);
    cJSON_AddNumberToObject(o, "flush_done_calls", (double)st.flush_done_calls);
    cJSON_AddNumberToObject(o, "ui_refresh_calls", (double)player_ui_refresh_calls());
    cJSON_AddNumberToObject(o, "pclk_hz", (double)st.pclk_hz);
    cJSON_AddNumberToObject(o, "spi_mode", st.spi_mode);
    cJSON_AddNumberToObject(o, "bl_level", st.bl_level);
    cJSON_AddNumberToObject(o, "sclk_level", st.sclk_level);
    cJSON_AddNumberToObject(o, "mosi_level", st.mosi_level);
    cJSON_AddNumberToObject(o, "cs_level", st.cs_level);
    cJSON_AddNumberToObject(o, "dc_level", st.dc_level);
    cJSON_AddNumberToObject(o, "rst_level", st.rst_level);
    cJSON_AddStringToObject(o, "panel", st.panel);
    cJSON_AddStringToObject(o, "touch", st.touch);
    return o;
}

static cJSON *bt_json(void)
{
    bt_audio_status_t st; bt_audio_get_status(&st);
    cJSON *o = cJSON_CreateObject();
    cJSON_AddBoolToObject(o, "initialized", st.initialized);
    cJSON_AddStringToObject(o, "init_error", st.init_error);
    cJSON_AddStringToObject(o, "conn_state", bt_audio_conn_state_name(st.conn_state));
    cJSON_AddBoolToObject(o, "connected", st.conn_state == BT_CONN_CONNECTED);
    cJSON_AddBoolToObject(o, "scanning", st.scanning);
    cJSON_AddBoolToObject(o, "codec_ready", st.codec_ready);
    cJSON_AddStringToObject(o, "local_address", st.local_address);
    cJSON_AddStringToObject(o, "peer_address", st.peer_address);
    cJSON_AddStringToObject(o, "peer_name", st.peer_name);
    cJSON_AddBoolToObject(o, "stream_requested", st.stream_requested);
    cJSON_AddBoolToObject(o, "audio_active", st.audio_active);
    cJSON_AddStringToObject(o, "media_state", st.media_state);
    cJSON_AddNumberToObject(o, "underruns", st.underruns);
    cJSON_AddNumberToObject(o, "bytes_supplied", (double)st.bytes_supplied);
    cJSON_AddNumberToObject(o, "media_mtu", st.media_mtu);
    cJSON_AddNumberToObject(o, "sbc_sample_rate", st.sbc_sample_rate);
    cJSON_AddNumberToObject(o, "sbc_channels", st.sbc_channels);
    cJSON_AddNumberToObject(o, "sbc_bitpool_max", st.sbc_bitpool_max);
    cJSON_AddStringToObject(o, "selected_codec", st.selected_codec);
    cJSON_AddStringToObject(o, "active_codec", st.active_codec);
    cJSON_AddNumberToObject(o, "codec_sample_rate", st.codec_sample_rate);
    cJSON_AddNumberToObject(o, "codec_channels", st.codec_channels);
    cJSON_AddNumberToObject(o, "codec_bitrate", st.codec_bitrate);
    cJSON_AddNumberToObject(o, "codec_packets", st.codec_packets);
    cJSON_AddNumberToObject(o, "codec_send_errors", st.codec_send_errors);
    cJSON_AddNumberToObject(o, "codec_debug_stage", st.codec_debug_stage);
    cJSON_AddNumberToObject(o, "codec_open_error", st.codec_open_error);
    cJSON_AddNumberToObject(o, "enc_in_sz", st.enc_in_sz);
    cJSON_AddNumberToObject(o, "enc_out_sz", st.enc_out_sz);
    cJSON_AddNumberToObject(o, "enc_us_avg", (double)st.enc_us_avg);
    cJSON_AddNumberToObject(o, "enc_us_max", (double)st.enc_us_max);
    cJSON_AddNumberToObject(o, "tx_core", st.tx_core);
    cJSON_AddNumberToObject(o, "send_us_avg", (double)st.send_us_avg);
    cJSON_AddNumberToObject(o, "send_us_max", (double)st.send_us_max);
    cJSON_AddNumberToObject(o, "enc_frames", (double)st.enc_frames);
    cJSON_AddNumberToObject(o, "peer_caps_mask", st.peer_caps_mask);
    cJSON_AddNumberToObject(o, "sep_reg_ok_mask", st.sep_reg_ok_mask);
    cJSON_AddNumberToObject(o, "last_sep_reg_fail", st.last_sep_reg_fail);
    cJSON_AddNumberToObject(o, "last_disc_reason", st.last_disc_reason);
    cJSON_AddBoolToObject(o, "cfg_valid", st.cfg_valid);
    cJSON_AddBoolToObject(o, "auto_fallback_active", st.auto_fallback_active);
    cJSON_AddStringToObject(o, "fallback_from", st.fallback_from);
    cJSON_AddStringToObject(o, "fallback_to", st.fallback_to);
    return o;
}

static cJSON *library_json(void)
{
    cJSON *data = cJSON_CreateObject();
    cJSON *tracks = cJSON_CreateArray();
    size_t count = music_library_count();
    for (size_t i = 0; i < count; i++) {
        music_track_view_t tv;
        if (!music_library_get_track(i, &tv)) continue;
        cJSON *t = cJSON_CreateObject();
        cJSON_AddNumberToObject(t, "index", (double)i);
        cJSON_AddStringToObject(t, "title", tv.title);
        cJSON_AddStringToObject(t, "path", tv.path);
        cJSON_AddStringToObject(t, "format", music_format_name(tv.format));
        cJSON_AddNumberToObject(t, "size", tv.size);
        cJSON_AddItemToArray(tracks, t);
    }
    cJSON_AddItemToObject(data, "tracks", tracks);
    cJSON_AddNumberToObject(data, "count", (double)count);
    cJSON_AddItemToObject(data, "storage", storage_json());
    return data;
}

static const char *esp_err_code(esp_err_t err, const char *invalid_state_code)
{
    if (err == ESP_OK) return "ok";
    if (err == ESP_ERR_INVALID_STATE) return invalid_state_code;
    if (err == ESP_ERR_INVALID_ARG) return "invalid_arg";
    if (err == ESP_ERR_TIMEOUT) return "busy";
    if (err == ESP_ERR_NOT_FOUND) return "not_found";
    if (err == ESP_ERR_NO_MEM) return "out_of_memory";
    return "internal_error";
}

static cJSON *get_args(cJSON *req)
{
    cJSON *args = cJSON_GetObjectItemCaseSensitive(req, "args");
    return cJSON_IsObject(args) ? args : NULL;
}

static void handle_command(cJSON *id, const char *cmd, cJSON *args)
{
    if (strcmp(cmd, "hello") == 0) {
        cJSON *d = cJSON_CreateObject();
        cJSON_AddStringToObject(d, "firmware_version", APP_FW_VERSION);
        cJSON_AddNumberToObject(d, "protocol_version", APP_PROTOCOL_VERSION);
        cJSON_AddStringToObject(d, "board", APP_BOARD_NAME);
        cJSON_AddStringToObject(d, "chip", "ESP32-S31");
        cJSON_AddStringToObject(d, "idf_version", esp_get_idf_version());
        cJSON *caps = cJSON_CreateArray();
        cJSON_AddItemToArray(caps, cJSON_CreateString("mp3"));
        cJSON_AddItemToArray(caps, cJSON_CreateString("flac"));
        cJSON_AddItemToArray(caps, cJSON_CreateString("wav"));
        cJSON_AddItemToArray(caps, cJSON_CreateString("a2dp_source"));
        cJSON_AddItemToArray(caps, cJSON_CreateString("aac_source"));
        cJSON_AddItemToArray(caps, cJSON_CreateString("lhdc_source"));
        cJSON_AddItemToArray(caps, cJSON_CreateString("codec_select"));
        cJSON_AddItemToArray(caps, cJSON_CreateString("seek"));
        cJSON_AddItemToArray(caps, cJSON_CreateString("sd_hotplug"));
        cJSON_AddItemToArray(caps, cJSON_CreateString("status_led"));
        cJSON_AddItemToArray(caps, cJSON_CreateString("display"));
        cJSON_AddItemToArray(caps, cJSON_CreateString("touch"));
        cJSON_AddItemToArray(caps, cJSON_CreateString("sdcard_fat32"));
        cJSON_AddItemToObject(d, "capabilities", caps);
        respond_ok(id, d); return;
    }
    if (strcmp(cmd, "ping") == 0) {
        cJSON *d = cJSON_CreateObject();
        cJSON_AddBoolToObject(d, "pong", true);
        cJSON_AddNumberToObject(d, "uptime_ms", (double)(esp_timer_get_time() / 1000));
        respond_ok(id, d); return;
    }
    if (strcmp(cmd, "status") == 0) {
        cJSON *d = cJSON_CreateObject();
        cJSON_AddStringToObject(d, "firmware_version", APP_FW_VERSION);
        cJSON_AddNumberToObject(d, "protocol_version", APP_PROTOCOL_VERSION);
        cJSON_AddStringToObject(d, "board", APP_BOARD_NAME);
        cJSON_AddNumberToObject(d, "uptime_ms", (double)(esp_timer_get_time() / 1000));
        cJSON_AddItemToObject(d, "storage", storage_json());
        cJSON_AddItemToObject(d, "playback", playback_json());
        cJSON_AddItemToObject(d, "bt", bt_json());
        cJSON_AddItemToObject(d, "led", led_json());
        cJSON_AddItemToObject(d, "display", display_json());

        /* Delta status: compare the dynamic top-level objects with the last
         * status snapshot. A polling client sends {"since": rev}: unchanged ->
         * one tiny line, changed -> only the changed blocks, stale -> full. */
        bool part_changed[STATUS_PART_COUNT] = {false};
        bool any_changed = false;
        for (int i = 0; i < STATUS_PART_COUNT; i++) {
            cJSON *part = cJSON_GetObjectItemCaseSensitive(d, k_status_parts[i]);
            char *txt = NULL;
            if (part != NULL) {
                const char *nm = k_status_parts[i];
                if (strcmp(nm, "display") == 0 || strcmp(nm, "bt") == 0 || strcmp(nm, "led") == 0) {
                    /* Compare only meaningful fields: diagnostic counters change
                     * constantly and would defeat the unchanged/delta fast path. */
                    cJSON *sig = cJSON_Duplicate(part, true);
                    if (sig != NULL) {
                        if (strcmp(nm, "display") == 0) {
                            cJSON_DeleteItemFromObject(sig, "ui_refresh_calls");
                            cJSON_DeleteItemFromObject(sig, "timer_calls");
                            cJSON_DeleteItemFromObject(sig, "flush_count");
                            cJSON_DeleteItemFromObject(sig, "flush_done_calls");
                            cJSON_DeleteItemFromObject(sig, "touch_irq_count");
                            cJSON_DeleteItemFromObject(sig, "lv_timer_max_ms");
                            cJSON_DeleteItemFromObject(sig, "bl_level");
                            cJSON_DeleteItemFromObject(sig, "sclk_level");
                            cJSON_DeleteItemFromObject(sig, "mosi_level");
                            cJSON_DeleteItemFromObject(sig, "cs_level");
                            cJSON_DeleteItemFromObject(sig, "dc_level");
                            cJSON_DeleteItemFromObject(sig, "rst_level");
                        } else if (strcmp(nm, "bt") == 0) {
                            cJSON_DeleteItemFromObject(sig, "bytes_supplied");
                            cJSON_DeleteItemFromObject(sig, "codec_packets");
                            cJSON_DeleteItemFromObject(sig, "enc_us_avg");
                            cJSON_DeleteItemFromObject(sig, "enc_us_max");
                            cJSON_DeleteItemFromObject(sig, "send_us_avg");
                            cJSON_DeleteItemFromObject(sig, "send_us_max");
                            cJSON_DeleteItemFromObject(sig, "enc_frames");
                            cJSON_DeleteItemFromObject(sig, "codec_debug_stage");
                        } else {
                            cJSON_DeleteItemFromObject(sig, "lit");
                        }
                        txt = cJSON_PrintUnformatted(sig);
                        cJSON_Delete(sig);
                    }
                } else {
                    txt = cJSON_PrintUnformatted(part);
                }
            }
            if (txt == NULL) continue;
            if (s_status_parts[i] == NULL || strcmp(txt, s_status_parts[i]) != 0) {
                part_changed[i] = true;
                any_changed = true;
                if (s_status_parts[i]) cJSON_free(s_status_parts[i]);
                s_status_parts[i] = txt;   /* keep this allocation in the cache */
            } else {
                cJSON_free(txt);
            }
        }
        if (any_changed) {
            s_status_rev++;
            if (s_status_rev == 0) s_status_rev = 1;
        }
        cJSON_AddNumberToObject(d, "rev", (double)s_status_rev);
        cJSON *since = (args != NULL) ? cJSON_GetObjectItemCaseSensitive(args, "since") : NULL;
        if (cJSON_IsNumber(since)) {
            uint32_t sv = (uint32_t)since->valuedouble;
            if (sv == s_status_rev) {
                cJSON_Delete(d);
                cJSON *o = cJSON_CreateObject();
                cJSON_AddNumberToObject(o, "rev", (double)s_status_rev);
                cJSON_AddBoolToObject(o, "unchanged", true);
                cJSON_AddNumberToObject(o, "uptime_ms", (double)(esp_timer_get_time() / 1000));
                respond_ok(id, o); return;
            }
            if (any_changed && sv + 1U == s_status_rev) {
                cJSON *o = cJSON_CreateObject();
                cJSON *delta = cJSON_CreateObject();
                cJSON_AddNumberToObject(o, "rev", (double)s_status_rev);
                cJSON_AddNumberToObject(o, "since", (double)sv);
                cJSON_AddNumberToObject(o, "uptime_ms", (double)(esp_timer_get_time() / 1000));
                for (int i = 0; i < STATUS_PART_COUNT; i++) {
                    if (!part_changed[i]) continue;
                    cJSON *part = cJSON_GetObjectItemCaseSensitive(d, k_status_parts[i]);
                    if (part) cJSON_AddItemToObject(delta, k_status_parts[i], cJSON_Duplicate(part, true));
                }
                cJSON_AddItemToObject(o, "delta", delta);
                cJSON_Delete(d);
                respond_ok(id, o); return;
            }
        }
        respond_ok(id, d); return;
    }
    if (strcmp(cmd, "library") == 0) { respond_ok(id, library_json()); return; }
    if (strcmp(cmd, "library.rescan") == 0) {
        esp_err_t err = music_library_rescan();
        if (err != ESP_OK) {
            music_library_status_t st; music_library_get_status(&st);
            respond_error(id, st.error_code[0] ? st.error_code : "rescan_failed", "microSD rescan failed"); return;
        }
        respond_ok(id, library_json()); return;
    }
    if (strcmp(cmd, "play") == 0) {
        if (music_library_count() == 0) { respond_error(id, "library_empty", "No MP3, FLAC or WAV files found on microSD"); return; }
        if (!bt_audio_is_stream_ready()) { respond_error(id, "bt_not_ready", "Connect an A2DP headphone and wait for codec ready"); return; }
        int track = -1; cJSON *t = args ? cJSON_GetObjectItemCaseSensitive(args, "track") : NULL;
        if (t != NULL) { if (!cJSON_IsNumber(t)) { respond_error(id, "invalid_arg", "track must be a number"); return; } track = t->valueint; }
        esp_err_t err = audio_player_play(track);
        if (err != ESP_OK) { respond_error(id, esp_err_code(err, "invalid_state"), "play rejected"); return; }
        cJSON *d = cJSON_CreateObject(); cJSON_AddBoolToObject(d, "accepted", true); respond_ok(id, d); return;
    }
    if (strcmp(cmd, "pause") == 0) {
        esp_err_t err = audio_player_pause();
        if (err != ESP_OK) { respond_error(id, esp_err_code(err, "not_playing"), "not playing"); return; }
        cJSON *d = cJSON_CreateObject(); cJSON_AddBoolToObject(d, "accepted", true); respond_ok(id, d); return;
    }
    if (strcmp(cmd, "resume") == 0) {
        if (!bt_audio_is_stream_ready()) { respond_error(id, "bt_not_ready", "Bluetooth stream is not ready"); return; }
        esp_err_t err = audio_player_resume();
        if (err != ESP_OK) { respond_error(id, esp_err_code(err, "not_paused"), "not paused"); return; }
        cJSON *d = cJSON_CreateObject(); cJSON_AddBoolToObject(d, "accepted", true); respond_ok(id, d); return;
    }
    if (strcmp(cmd, "stop") == 0) {
        esp_err_t err = audio_player_stop();
        if (err != ESP_OK) { respond_error(id, esp_err_code(err, "invalid_state"), "stop rejected"); return; }
        cJSON *d = cJSON_CreateObject(); cJSON_AddBoolToObject(d, "accepted", true); respond_ok(id, d); return;
    }
    if (strcmp(cmd, "seek") == 0) {
        cJSON *p = args ? cJSON_GetObjectItemCaseSensitive(args, "position_ms") : NULL;
        if (!cJSON_IsNumber(p) || p->valuedouble < 0 || p->valuedouble > 2147483647.0) { respond_error(id, "invalid_arg", "position_ms must be a non-negative integer"); return; }
        uint32_t pos_ms = (uint32_t)p->valuedouble;
        esp_err_t err = audio_player_seek(pos_ms);
        if (err != ESP_OK) { respond_error(id, esp_err_code(err, "seek_unavailable"), "seek requires playing or paused track"); return; }
        cJSON *d = cJSON_CreateObject(); cJSON_AddBoolToObject(d, "accepted", true); cJSON_AddNumberToObject(d, "position_ms", pos_ms); respond_ok(id, d); return;
    }
    if (strcmp(cmd, "next") == 0 || strcmp(cmd, "prev") == 0) {
        if (music_library_count() == 0) { respond_error(id, "library_empty", "No tracks"); return; }
        esp_err_t err = strcmp(cmd, "next") == 0 ? audio_player_next() : audio_player_prev();
        if (err != ESP_OK) { respond_error(id, esp_err_code(err, "invalid_state"), "track change rejected"); return; }
        cJSON *d = cJSON_CreateObject(); cJSON_AddBoolToObject(d, "accepted", true); respond_ok(id, d); return;
    }
    if (strcmp(cmd, "volume") == 0) {
        cJSON *v = args ? cJSON_GetObjectItemCaseSensitive(args, "value") : NULL;
        if (!cJSON_IsNumber(v) || v->valueint < 0 || v->valueint > 100) { respond_error(id, "invalid_arg", "volume must be 0..100"); return; }
        audio_player_set_volume(v->valueint);
        (void)audio_player_persist_volume();
        cJSON *ev = cJSON_CreateObject(); cJSON_AddNumberToObject(ev, "value", v->valueint); protocol_emit_event("playback_volume", ev);
        cJSON *d = cJSON_CreateObject(); cJSON_AddNumberToObject(d, "value", v->valueint); respond_ok(id, d); return;
    }
    if (strcmp(cmd, "bt.scan") == 0) {
        int seconds = 12; cJSON *s = args ? cJSON_GetObjectItemCaseSensitive(args, "seconds") : NULL;
        if (s != NULL) { if (!cJSON_IsNumber(s)) { respond_error(id, "invalid_arg", "seconds must be a number"); return; } seconds = s->valueint; }
        esp_err_t err = bt_audio_start_scan(seconds);
        if (err != ESP_OK) { respond_error(id, esp_err_code(err, "bt_busy"), "Scan requires initialized Bluetooth and no active connection"); return; }
        cJSON *d = cJSON_CreateObject(); cJSON_AddBoolToObject(d, "accepted", true); respond_ok(id, d); return;
    }
    if (strcmp(cmd, "bt.scan_stop") == 0) {
        esp_err_t err = bt_audio_stop_scan();
        if (err != ESP_OK) { respond_error(id, esp_err_code(err, "not_scanning"), "Not scanning"); return; }
        cJSON *d = cJSON_CreateObject(); cJSON_AddBoolToObject(d, "accepted", true); respond_ok(id, d); return;
    }
    if (strcmp(cmd, "bt.devices") == 0) {
        bt_device_info_t devs[APP_MAX_SCAN_DEVICES];
        size_t n = bt_audio_get_devices(devs, APP_MAX_SCAN_DEVICES);
        cJSON *d = cJSON_CreateObject(); cJSON *arr = cJSON_CreateArray();
        for (size_t i = 0; i < n; i++) {
            cJSON *o = cJSON_CreateObject();
            cJSON_AddStringToObject(o, "address", devs[i].address);
            cJSON_AddStringToObject(o, "name", devs[i].name);
            cJSON_AddNumberToObject(o, "cod", (double)devs[i].cod);
            cJSON_AddNumberToObject(o, "rssi", devs[i].rssi);
            cJSON_AddBoolToObject(o, "audio", devs[i].audio);
            cJSON_AddBoolToObject(o, "has_name", devs[i].has_name);
            cJSON_AddItemToArray(arr, o);
        }
        cJSON_AddItemToObject(d, "devices", arr); cJSON_AddNumberToObject(d, "count", (double)n); respond_ok(id, d); return;
    }
    if (strcmp(cmd, "bt.connect") == 0) {
        cJSON *a = args ? cJSON_GetObjectItemCaseSensitive(args, "address") : NULL;
        cJSON *n = args ? cJSON_GetObjectItemCaseSensitive(args, "name") : NULL;
        if (!cJSON_IsString(a)) { respond_error(id, "invalid_arg", "address is required"); return; }
        const char *name = cJSON_IsString(n) ? n->valuestring : NULL;
        esp_err_t err = bt_audio_connect(a->valuestring, name);
        if (err != ESP_OK) { respond_error(id, err == ESP_ERR_INVALID_ARG ? "invalid_address" : esp_err_code(err, "bt_busy"), "Connect rejected"); return; }
        cJSON *d = cJSON_CreateObject(); cJSON_AddBoolToObject(d, "accepted", true); respond_ok(id, d); return;
    }
    if (strcmp(cmd, "bt.disconnect") == 0) {
        esp_err_t err = bt_audio_disconnect();
        if (err != ESP_OK) { respond_error(id, esp_err_code(err, "not_connected"), "Disconnect rejected"); return; }
        cJSON *d = cJSON_CreateObject(); cJSON_AddBoolToObject(d, "accepted", true); respond_ok(id, d); return;
    }
    if (strcmp(cmd, "bt.set_codec") == 0) {
        cJSON *c = args ? cJSON_GetObjectItemCaseSensitive(args, "codec") : NULL;
        if (!cJSON_IsString(c)) { respond_error(id, "invalid_arg", "codec must be sbc, aac or lhdc"); return; }
        esp_err_t err = bt_audio_set_codec(c->valuestring);
        if (err == ESP_ERR_INVALID_ARG) { respond_error(id, "invalid_arg", "codec must be sbc, aac or lhdc"); return; }
        if (err != ESP_OK) { respond_error(id, esp_err_code(err, "bt_busy"), "Codec change rejected while connecting or no Bluetooth"); return; }
        cJSON *d = cJSON_CreateObject(); cJSON_AddBoolToObject(d, "accepted", true); cJSON_AddStringToObject(d, "codec", c->valuestring); respond_ok(id, d); return;
    }
    if (strcmp(cmd, "display.gpio_probe") == 0) {
        /* Diagnostics: read back current IO2..IO10 input levels only. */
        static const int pins[] = {2,3,4,5,6,7,8,9,10};
        cJSON *arr = cJSON_CreateArray();
        for (size_t i = 0; i < sizeof(pins)/sizeof(pins[0]); i++) {
            cJSON_AddItemToArray(arr, cJSON_CreateNumber(gpio_get_level((gpio_num_t)pins[i])));
        }
        respond_ok(id, arr); return;
    }
    if (strcmp(cmd, "display.set_spi_mode") == 0) {
        cJSON *m = args ? cJSON_GetObjectItemCaseSensitive(args, "mode") : NULL;
        if (!cJSON_IsNumber(m) || m->valueint < 0 || m->valueint > 3) {
            respond_error(id, "invalid_arg", "mode must be 0..3"); return;
        }
        cJSON *hz = args ? cJSON_GetObjectItemCaseSensitive(args, "pclk_hz") : NULL;
        uint32_t pclk = (cJSON_IsNumber(hz) && hz->valuedouble >= 100000 && hz->valuedouble <= 40000000)
                        ? (uint32_t)hz->valuedouble : 0;
        esp_err_t err = display_port_set_spi_mode(m->valueint, pclk);
        if (err != ESP_OK) { respond_error(id, "display_error", esp_err_to_name(err)); return; }
        cJSON *d = cJSON_CreateObject();
        cJSON_AddNumberToObject(d, "mode", m->valueint);

        respond_ok(id, d); return;
    }
    if (strcmp(cmd, "display.test_pattern") == 0) {
        cJSON *p = args ? cJSON_GetObjectItemCaseSensitive(args, "color") : NULL;
        const char *name = cJSON_IsString(p) ? p->valuestring : "red";
        uint16_t rgb;
        if (strcmp(name, "red") == 0) rgb = 0xF800;
        else if (strcmp(name, "green") == 0) rgb = 0x07E0;
        else if (strcmp(name, "blue") == 0) rgb = 0x001F;
        else if (strcmp(name, "white") == 0) rgb = 0xFFFF;
        else if (strcmp(name, "black") == 0) rgb = 0x0000;
        else { respond_error(id, "invalid_arg", "color must be red|green|blue|white|black"); return; }
        esp_err_t err = display_port_fill_color(rgb);
        if (err != ESP_OK) {
            char msg[96];
            snprintf(msg, sizeof(msg), "fill failed: %s", esp_err_to_name(err));
            respond_error(id, esp_err_code(err, "display_error"), msg);
            return;
        }
        cJSON *d = cJSON_CreateObject(); cJSON_AddStringToObject(d, "color", name); respond_ok(id, d); return;
    }
    if (strcmp(cmd, "diag") == 0) {
        cJSON *d = cJSON_CreateObject();
        cJSON_AddNumberToObject(d, "heap_internal_free", (double)heap_caps_get_free_size(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT));
        cJSON_AddNumberToObject(d, "heap_internal_min_free", (double)heap_caps_get_minimum_free_size(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT));
        cJSON_AddNumberToObject(d, "heap_largest_internal", (double)heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT));
        cJSON_AddNumberToObject(d, "heap_psram_free", (double)heap_caps_get_free_size(MALLOC_CAP_SPIRAM));
        cJSON_AddStringToObject(d, "idf_version", esp_get_idf_version());
        cJSON_AddStringToObject(d, "reset_reason", "n/a");
        cJSON_AddNumberToObject(d, "uptime_ms", (double)(esp_timer_get_time() / 1000));
        cJSON_AddNumberToObject(d, "cpu_mhz", (double)esp_clk_cpu_freq() / 1000000.0);
        {   /* Per-task run-time statistics (needs FREERTOS_GENERATE_RUN_TIME_STATS) */
            enum { DIAG_MAX_TASKS = 48 };
            static TaskStatus_t s_tasks[DIAG_MAX_TASKS];
            uint32_t total_rt = 0;
            UBaseType_t n = uxTaskGetSystemState(s_tasks, DIAG_MAX_TASKS, &total_rt);
            cJSON *arr = cJSON_CreateArray();
            for (UBaseType_t i = 0; i < n; i++) {
                cJSON *t = cJSON_CreateObject();
                cJSON_AddStringToObject(t, "n", s_tasks[i].pcTaskName);
                cJSON_AddNumberToObject(t, "prio", s_tasks[i].uxCurrentPriority);
                cJSON_AddNumberToObject(t, "core", s_tasks[i].xCoreID);
                cJSON_AddNumberToObject(t, "rt", (double)s_tasks[i].ulRunTimeCounter);
                cJSON_AddItemToArray(arr, t);
            }
            cJSON_AddItemToObject(d, "tasks", arr);
            cJSON_AddNumberToObject(d, "rt_total", (double)total_rt);
        }
        cJSON_AddBoolToObject(d, "usb_driver_ready", s_driver_ready);
        cJSON_AddItemToObject(d, "playback", playback_json());
        cJSON_AddItemToObject(d, "bt", bt_json());
        cJSON_AddItemToObject(d, "led", led_json());
        cJSON_AddItemToObject(d, "display", display_json());
        respond_ok(id, d); return;
    }
    if (strcmp(cmd, "batch") == 0) {
        if (s_batch_mode) { respond_error(id, "nested_batch", "batch cannot be nested"); return; }
        cJSON *reqs = (args != NULL) ? cJSON_GetObjectItemCaseSensitive(args, "requests") : NULL;
        if (!cJSON_IsArray(reqs)) { respond_error(id, "invalid_arg", "requests array required"); return; }
        int n = cJSON_GetArraySize(reqs);
        if (n <= 0 || n > 16) { respond_error(id, "invalid_arg", "requests must contain 1..16 items"); return; }
        cJSON *results = cJSON_CreateArray();
        if (results == NULL) { respond_error(id, "out_of_memory", NULL); return; }
        cJSON *saved_results = s_batch_results;
        s_batch_results = results;
        s_batch_mode = true;
        for (int i = 0; i < n; i++) {
            cJSON *item = cJSON_GetArrayItem(reqs, i);
            cJSON *sc = item ? cJSON_GetObjectItemCaseSensitive(item, "cmd") : NULL;
            if (!cJSON_IsString(sc) || sc->valuestring == NULL || strcmp(sc->valuestring, "batch") == 0) {
                cJSON *e = cJSON_CreateObject();
                cJSON_AddBoolToObject(e, "ok", false);
                cJSON_AddStringToObject(e, "error", "invalid_arg");
                cJSON_AddStringToObject(e, "message", "batch item needs a cmd string (nested batch not allowed)");
                cJSON_AddItemToArray(results, e);
                continue;
            }
            char subcmd[48];
            snprintf(subcmd, sizeof(subcmd), "%s", sc->valuestring);
            cJSON *sargs = cJSON_GetObjectItemCaseSensitive(item, "args");
            if (sargs != NULL && !cJSON_IsObject(sargs)) sargs = NULL;
            handle_command(NULL, subcmd, sargs);
        }
        s_batch_mode = false;
        s_batch_results = saved_results;
        cJSON *d = cJSON_CreateObject();
        cJSON_AddNumberToObject(d, "count", n);
        cJSON_AddItemToObject(d, "results", results);
        respond_ok(id, d); return;
    }
    respond_error(id, "unknown_cmd", "Unknown command");
}

static void handle_line(char *line)
{
    cJSON *req = cJSON_Parse(line);
    if (req == NULL) { respond_error(NULL, "bad_json", "Invalid JSON request"); return; }
    cJSON *id = cJSON_GetObjectItemCaseSensitive(req, "id");
    cJSON *cmd = cJSON_GetObjectItemCaseSensitive(req, "cmd");
    if (!cJSON_IsString(cmd) || cmd->valuestring == NULL) { respond_error(id, "missing_cmd", "cmd string is required"); cJSON_Delete(req); return; }
    char cmd_copy[48]; snprintf(cmd_copy, sizeof(cmd_copy), "%s", cmd->valuestring);
    handle_command(id, cmd_copy, get_args(req));
    cJSON_Delete(req);
}

static void protocol_reader_task(void *arg)
{
    (void)arg;
    char line[APP_CMD_LINE_MAX];
    size_t pos = 0;
    bool overflow = false;
    uint8_t chunk[512];
    for (;;) {
        int n = usb_serial_jtag_read_bytes(chunk, sizeof(chunk), pdMS_TO_TICKS(100));
        for (int i = 0; i < n; i++) {
            char c = (char)chunk[i];
            if (c == '\n') {
                if (overflow) { respond_error(NULL, "line_too_long", "Request exceeds 4095 bytes"); }
                else {
                    while (pos > 0 && (line[pos - 1] == '\r' || line[pos - 1] == ' ')) pos--;
                    line[pos] = '\0';
                    if (pos > 0) handle_line(line);
                }
                pos = 0; overflow = false;
            } else if (c != '\r') {
                if (pos + 1U < sizeof(line)) line[pos++] = c; else overflow = true;
            }
        }
    }
}

void protocol_start(void)
{
    if (s_started || !s_driver_ready) return;
    /* Core 1 is mostly idle (only a2dp_tx, prio 12, ~26% in LHDC) while core 0
     * carries LVGL/touch. Pinning the serial reader to core 1 stops heavy
     * status polling from starving the UI task (prio 5 vs 3 on core 0). */
    /* batch recurses into handle_command once; the 4 KiB line buffer plus that
     * frame exceed the old 12 KiB stack (Stack protection fault observed) -> 24 KiB. */
    if (xTaskCreatePinnedToCore(protocol_reader_task, "protocol_rx", APP_SERIAL_TASK_STACK * 2U, NULL, APP_SERIAL_TASK_PRIO, NULL, APP_SERIAL_TASK_CORE) != pdPASS) {
        ESP_LOGE(TAG, "protocol task create failed"); return;
    }
    s_started = true;
}
