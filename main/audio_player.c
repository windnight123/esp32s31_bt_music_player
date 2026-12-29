#include "audio_player.h"
#include <stdatomic.h>
#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/queue.h"
#include "freertos/semphr.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "minimp3.h"
#include "minimp3_ex.h"
#include "dr_flac.h"
#include "wav_reader.h"
#include "pcm_ring.h"
#include "resampler.h"
#include "music_library.h"
#include "bt_audio.h"
#include "protocol.h"
#include "settings_store.h"

static const char *TAG = "audio_player";

typedef enum {
    PCMD_PLAY = 1,
    PCMD_PAUSE,
    PCMD_RESUME,
    PCMD_STOP,
    PCMD_NEXT,
    PCMD_PREV,
    PCMD_BT_LOST,
    PCMD_SEEK,
    PCMD_SD_LOST,
    PCMD_TOGGLE_PLAY_PAUSE,
} player_cmd_type_t;

typedef struct {
    uint8_t type;
    int value;
} player_cmd_t;

typedef struct {
    bool open;
    bool is_flac;
    bool is_wav;
    FILE *file;
    drflac *flac;
    wav_reader_t wav;
    mp3dec_ex_t *mp3ex;   /* PSRAM-backed seekable MP3 decoder (minimp3_ex) */
    mp3dec_io_t mp3io;
    uint64_t total_frames; /* native-rate PCM frames per channel */
    uint32_t sample_rate;
    uint32_t channels;
    stereo_resampler_t resampler;
} decoder_t;

enum { DEC_OK = 0, DEC_EOF = 1, DEC_ERR = -1 };

static QueueHandle_t s_cmd_q;
static SemaphoreHandle_t s_state_lock;
static TaskHandle_t s_task;
static audio_player_state_t s_state = AUDIO_PLAYER_STOPPED;
static int32_t s_track_index = -1;
static char s_title[256];
static char s_path[APP_TRACK_PATH_MAX];
static char s_format[8];
static uint32_t s_sample_rate;
static uint32_t s_channels;
static uint64_t s_decoded_frames;
static uint32_t s_duration_ms;
static uint32_t s_position_base_ms;
static uint64_t s_played_frames;
static atomic_bool s_dec_is_open;
static char s_last_error[48];
static atomic_int s_volume = APP_DEFAULT_VOLUME;

static uint8_t *s_ring_mem;
static uint8_t *s_wav_scratch;
static int16_t *s_pcm_buf;
static int16_t *s_stereo_buf;
static int16_t *s_out_buf;
static pcm_ring_t s_ring;
static decoder_t s_dec;
static bool s_decoder_eof;
static bool s_stream_requested;
/* Paused / seek keep-alive: keep the A2DP stream and encoder running and
 * feed silence from the A2DP TX loop. Ring data and the playback position
 * must not advance while this is set (see audio_player_pcm_read). */
static atomic_bool s_tx_silence;
/* Bumped whenever the PCM ring is reset; a read that started before the
 * reset must not add its frames to the new position. */
static atomic_uint s_stream_gen;
/* Pause start (us) for the keep-alive expiry check. */
static int64_t s_pause_started_us;
static size_t s_pending_bytes;
static size_t s_pending_off;
/* PCM source of the pending chunk. 44.1 kHz stereo points straight at
 * s_pcm_buf (zero-copy pass-through); other rates use s_stereo_buf/s_out_buf. */
static const int16_t *s_pending_src;

static void *alloc_psram(size_t size)
{
    void *p = heap_caps_malloc(size, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (p == NULL) p = heap_caps_malloc(size, MALLOC_CAP_8BIT);
    return p;
}

const char *audio_player_state_name(audio_player_state_t state)
{
    switch (state) {
    case AUDIO_PLAYER_PLAYING: return "playing";
    case AUDIO_PLAYER_PAUSED: return "paused";
    case AUDIO_PLAYER_ERROR: return "error";
    default: return "stopped";
    }
}

static size_t mp3_io_read_cb(void *buf, size_t size, void *user_data)
{
    FILE *file = (FILE *)user_data;
    if (file == NULL || buf == NULL || size == 0) return 0;
    return fread(buf, 1, size, file);
}

static int mp3_io_seek_cb(uint64_t position, void *user_data)
{
    FILE *file = (FILE *)user_data;
    if (file == NULL || position > 0x7FFFFFFFULL) return -1;
    return fseek(file, (long)position, SEEK_SET) == 0 ? 0 : -1;
}

static uint32_t decoder_duration_ms(const decoder_t *d)
{
    if (d == NULL || d->sample_rate == 0 || d->total_frames == 0) return 0;
    uint64_t ms = (d->total_frames * 1000ULL + d->sample_rate / 2U) / d->sample_rate;
    return ms > UINT32_MAX ? UINT32_MAX : (uint32_t)ms;
}

static void decoder_close(decoder_t *d)
{
    atomic_store(&s_dec_is_open, false);
    if (d == NULL) return;
    if (d->flac != NULL) drflac_close(d->flac);
    if (d->mp3ex != NULL) { mp3dec_ex_close(d->mp3ex); free(d->mp3ex); }
    if (d->file != NULL) fclose(d->file);
    memset(d, 0, sizeof(*d));
}

static esp_err_t decoder_open(decoder_t *d, const char *path, music_format_t fmt)
{
    memset(d, 0, sizeof(*d));
    if (fmt == MUSIC_FORMAT_WAV) {
        d->file = fopen(path, "rb");
        if (d->file == NULL) return ESP_ERR_NOT_FOUND;
        int wr = wav_reader_open(&d->wav, d->file);
        if (wr != WAV_OK) {
            fclose(d->file);
            memset(d, 0, sizeof(*d));
            return (wr == WAV_ERR_UNSUPPORTED) ? ESP_ERR_NOT_SUPPORTED : ESP_ERR_INVALID_RESPONSE;
        }
        if (s_wav_scratch == NULL) {
            fclose(d->file);
            memset(d, 0, sizeof(*d));
            return ESP_ERR_NO_MEM;
        }
        d->is_wav = true;
        d->sample_rate = d->wav.sample_rate;
        d->channels = d->wav.channels;
        d->total_frames = d->wav.block_align ? d->wav.data_size / d->wav.block_align : 0;
        stereo_resampler_init(&d->resampler, d->sample_rate);
        d->open = true;
        atomic_store(&s_dec_is_open, true);
        return ESP_OK;
    }
    if (fmt == MUSIC_FORMAT_FLAC) {
        d->flac = drflac_open_file(path, NULL);
        if (d->flac == NULL) return ESP_ERR_INVALID_RESPONSE;
        uint32_t sr = d->flac->sampleRate;
        uint32_t ch = d->flac->channels;
        if (sr < 8000 || sr > 192000 || ch < 1 || ch > 2) {
            drflac_close(d->flac);
            memset(d, 0, sizeof(*d));
            return ESP_ERR_NOT_SUPPORTED;
        }
        d->is_flac = true;
        d->sample_rate = sr;
        d->channels = ch;
        d->total_frames = d->flac->totalPCMFrameCount;
        stereo_resampler_init(&d->resampler, sr);
        d->open = true;
        atomic_store(&s_dec_is_open, true);
        return ESP_OK;
    }
    if (fmt == MUSIC_FORMAT_MP3) {
        d->file = fopen(path, "rb");
        if (d->file == NULL) return ESP_ERR_NOT_FOUND;
        d->mp3ex = (mp3dec_ex_t *)alloc_psram(sizeof(*d->mp3ex));
        if (d->mp3ex == NULL) {
            fclose(d->file);
            memset(d, 0, sizeof(*d));
            return ESP_ERR_NO_MEM;
        }
        d->mp3io.read = mp3_io_read_cb; d->mp3io.read_data = d->file;
        d->mp3io.seek = mp3_io_seek_cb; d->mp3io.seek_data = d->file;
        int mr = mp3dec_ex_open_cb(d->mp3ex, &d->mp3io, MP3D_SEEK_TO_SAMPLE);
        if (mr != 0 || d->mp3ex->info.hz == 0 || d->mp3ex->info.channels < 1 || d->mp3ex->info.channels > 2 ||
            d->mp3ex->info.hz < 8000 || d->mp3ex->info.hz > 96000) {
            if (d->mp3ex != NULL) { mp3dec_ex_close(d->mp3ex); free(d->mp3ex); d->mp3ex = NULL; }
            fclose(d->file);
            memset(d, 0, sizeof(*d));
            return ESP_ERR_INVALID_RESPONSE;
        }
        d->is_flac = false;
        d->sample_rate = (uint32_t)d->mp3ex->info.hz;
        d->channels = (uint32_t)d->mp3ex->info.channels;
        d->total_frames = d->mp3ex->samples / (uint64_t)d->channels;
        stereo_resampler_init(&d->resampler, d->sample_rate);
        d->open = true;
        ESP_LOGI(TAG, "MP3 opened via minimp3_ex: %" PRIu32 " Hz, %" PRIu32 " ch, %llu frames",
                 d->sample_rate, d->channels, (unsigned long long)d->total_frames);
        atomic_store(&s_dec_is_open, true);
        return ESP_OK;
    }
    return ESP_ERR_NOT_SUPPORTED;
}

static int decoder_read_chunk(decoder_t *d, size_t *out_frames)
{
    *out_frames = 0;
    if (!d->open) return DEC_EOF;
    if (d->is_wav) {
        size_t got = 0;
        int wr = wav_reader_read_s16(&d->wav, s_pcm_buf, APP_CODEC_IN_MAX_FRAMES, &got,
                                     s_wav_scratch, APP_WAV_SCRATCH_BYTES);
        if (wr == WAV_EOF) return DEC_EOF;
        if (wr != WAV_OK) return DEC_ERR;
        if (got == 0) return DEC_EOF;
        *out_frames = got;
        return DEC_OK;
    }
    if (d->is_flac) {
        drflac_uint64 got = drflac_read_pcm_frames_s16(d->flac, APP_CODEC_IN_MAX_FRAMES, s_pcm_buf);
        if (got == 0) return DEC_EOF;
        *out_frames = (size_t)got;
        return DEC_OK;
    }

    /* MP3 is decoded through minimp3_ex (sample-accurate seek + duration). */
    if (d->mp3ex != NULL && d->channels > 0) {
        size_t want_samples = APP_CODEC_IN_MAX_FRAMES * (size_t)d->channels;
        size_t got_samples = mp3dec_ex_read(d->mp3ex, s_pcm_buf, want_samples);
        if (got_samples == 0) {
            if (d->mp3ex->last_error != 0 && d->mp3ex->last_error != MP3D_E_USER) return DEC_ERR;
            return DEC_EOF;
        }
        *out_frames = got_samples / (size_t)d->channels;
        return *out_frames > 0 ? DEC_OK : DEC_EOF;
    }
    return DEC_ERR;
}

static bool decoder_seek_to_ms(decoder_t *d, uint32_t ms, uint64_t *target_frame_out)
{
    if (d == NULL || !d->open || d->sample_rate == 0) return false;
    uint64_t target = ((uint64_t)ms * (uint64_t)d->sample_rate) / 1000ULL;
    if (d->total_frames > 0) {
        uint64_t max_frame = d->total_frames > 1 ? d->total_frames - 1 : 0;
        if (target > max_frame) target = max_frame;
    }
    if (d->is_wav) {
        if (wav_reader_seek_frame(&d->wav, (uint32_t)target) != WAV_OK) return false;
    } else if (d->is_flac) {
        if (!drflac_seek_to_pcm_frame(d->flac, target)) return false;
    } else if (d->mp3ex != NULL) {
        if (mp3dec_ex_seek(d->mp3ex, target * (uint64_t)d->channels) != 0) return false;
    } else {
        return false;
    }
    stereo_resampler_init(&d->resampler, d->sample_rate);
    if (target_frame_out != NULL) *target_frame_out = target;
    return true;
}

static void emit_state_event(void)
{
    audio_player_status_t st;
    audio_player_get_status(&st);
    cJSON *d = cJSON_CreateObject();
    cJSON_AddStringToObject(d, "state", audio_player_state_name(st.state));
    cJSON_AddNumberToObject(d, "track_index", st.track_index);
    cJSON_AddStringToObject(d, "title", st.title);
    cJSON_AddStringToObject(d, "format", st.format);
    cJSON_AddStringToObject(d, "error", st.last_error);
    cJSON_AddNumberToObject(d, "sample_rate", st.sample_rate);
    cJSON_AddNumberToObject(d, "channels", st.channels);
    cJSON_AddNumberToObject(d, "volume", st.volume);
    cJSON_AddNumberToObject(d, "buffer_bytes", (double)st.buffer_bytes);
    cJSON_AddNumberToObject(d, "buffer_capacity", (double)st.buffer_capacity);
    cJSON_AddNumberToObject(d, "position_ms", st.position_ms);
    cJSON_AddNumberToObject(d, "duration_ms", st.duration_ms);
    protocol_emit_event("playback_state", d);
    bt_audio_avrc_update(st.title, st.duration_ms, st.position_ms, (int)st.state);
}

static void emit_error_event(const char *code)
{
    cJSON *d = cJSON_CreateObject();
    cJSON_AddStringToObject(d, "code", code);
    protocol_emit_event("playback_error", d);
}

static void set_shared_error(const char *code)
{
    xSemaphoreTake(s_state_lock, portMAX_DELAY);
    snprintf(s_last_error, sizeof(s_last_error), "%s", code);
    xSemaphoreGive(s_state_lock);
}

static void update_shared_sr_ch(uint32_t sr, uint32_t ch)
{
    bool changed = false;
    xSemaphoreTake(s_state_lock, portMAX_DELAY);
    if (s_sample_rate != sr || s_channels != ch) {
        s_sample_rate = sr;
        s_channels = ch;
        changed = true;
    }
    xSemaphoreGive(s_state_lock);
    if (changed) emit_state_event();
}

static void reset_ring_and_pending(void)
{
    atomic_fetch_add(&s_stream_gen, 1);
    s_pending_bytes = 0;
    s_pending_off = 0;
    s_pending_src = NULL;
    pcm_ring_reset(&s_ring);
}

static void fail_playback(const char *code)
{
    s_stream_requested = false;
    bt_audio_request_stream(false);
    atomic_store(&s_tx_silence, false);
    reset_ring_and_pending();
    decoder_close(&s_dec);
    s_decoder_eof = false;
    xSemaphoreTake(s_state_lock, portMAX_DELAY);
    s_state = AUDIO_PLAYER_ERROR;
    snprintf(s_last_error, sizeof(s_last_error), "%s", code);
    s_duration_ms = 0;
    s_position_base_ms = 0;
    s_played_frames = 0;
    xSemaphoreGive(s_state_lock);
    emit_state_event();
    emit_error_event(code);
}

static bool load_track_metadata(int index, music_track_view_t *tv)
{
    if (!music_library_get_track((size_t)index, tv)) return false;
    xSemaphoreTake(s_state_lock, portMAX_DELAY);
    s_track_index = index;
    snprintf(s_title, sizeof(s_title), "%s", tv->title);
    snprintf(s_path, sizeof(s_path), "%s", tv->path);
    snprintf(s_format, sizeof(s_format), "%s", music_format_name(tv->format));
    s_sample_rate = 0;
    s_channels = 0;
    s_decoded_frames = 0;
    s_duration_ms = 0;
    s_position_base_ms = 0;
    s_played_frames = 0;
    xSemaphoreGive(s_state_lock);
    return true;
}

static void maybe_request_stream(void)
{
    if (s_state != AUDIO_PLAYER_PLAYING || !s_dec.open) return;
    if (pcm_ring_used(&s_ring) < APP_PCM_PREBUFFER_BYTES && !s_decoder_eof) return;
    /* PCM is ready again: switch the TX loop back from keep-alive silence to
     * real audio, then (re)start the A2DP stream if it is not running. */
    if (atomic_load(&s_tx_silence)) atomic_store(&s_tx_silence, false);
    if (s_stream_requested) return;
    s_stream_requested = true;
    bt_audio_request_stream(true);
}

static void handle_play(int index)
{
    if (index < 0) {
        xSemaphoreTake(s_state_lock, portMAX_DELAY);
        index = s_track_index;
        xSemaphoreGive(s_state_lock);
    }
    music_track_view_t tv;
    if (index < 0 || !music_library_get_track((size_t)index, &tv)) {
        fail_playback("bad_track");
        return;
    }
    /* Track switch during playback: keep the A2DP stream and encoder running
     * (SUSPEND/START round-trip caused audible stalls and L/R drift). Only
     * clear the PCM ring; the decoder loop refills it and the encoder keeps
     * pacing packets. If the stream was not started yet, start it as usual. */
    atomic_store(&s_tx_silence, true);
    if (!s_stream_requested) {
        bt_audio_request_stream(false);
    }
    reset_ring_and_pending();
    decoder_close(&s_dec);
    s_decoder_eof = false;
    load_track_metadata(index, &tv);
    esp_err_t err = decoder_open(&s_dec, tv.path, tv.format);
    if (err != ESP_OK) {
        fail_playback(err == ESP_ERR_NOT_FOUND ? "open_failed" : "codec_open_failed");
        return;
    }
    xSemaphoreTake(s_state_lock, portMAX_DELAY);
    s_state = AUDIO_PLAYER_PLAYING;
    s_last_error[0] = '\0';
    s_sample_rate = s_dec.sample_rate;
    s_channels = s_dec.channels;
    s_duration_ms = decoder_duration_ms(&s_dec);
    s_position_base_ms = 0;
    s_played_frames = 0;
    xSemaphoreGive(s_state_lock);
    ESP_LOGI(TAG, "playing track %d (%s), duration %" PRIu32 " ms", index, music_format_name(tv.format), s_duration_ms);
    emit_state_event();
}

static void handle_pause(void)
{
    bool changed = false;
    xSemaphoreTake(s_state_lock, portMAX_DELAY);
    if (s_state == AUDIO_PLAYER_PLAYING) {
        s_state = AUDIO_PLAYER_PAUSED;
        changed = true;
    }
    xSemaphoreGive(s_state_lock);
    if (changed) {
        if (s_stream_requested) {
#if APP_PAUSE_KEEPALIVE_MS > 0
            /* Short pause: keep the A2DP stream and encoder alive and feed
             * silence. NO SUSPEND/START, no encoder reopen, and the sink's
             * jitter buffer is not drained - resume is just the next frame. */
            s_pause_started_us = esp_timer_get_time();
            atomic_store(&s_tx_silence, true);
#else
            s_stream_requested = false;
            bt_audio_request_stream(false);
#endif
        }
        emit_state_event();
    }
}

static void handle_resume(void)
{
    bool changed = false;
    xSemaphoreTake(s_state_lock, portMAX_DELAY);
    if (s_state == AUDIO_PLAYER_PAUSED && s_dec.open) {
        s_state = AUDIO_PLAYER_PLAYING;
        s_last_error[0] = '\0';
        changed = true;
    }
    xSemaphoreGive(s_state_lock);
    if (changed) {
        /* Start/resume the stream BEFORE the (possibly blocking) USB event
         * write: a full serial TX ring must not delay audio coming back. */
        maybe_request_stream();
        emit_state_event();
    }
}

static void handle_stop(void)
{
    s_stream_requested = false;
    bt_audio_request_stream(false);
    atomic_store(&s_tx_silence, false);
    reset_ring_and_pending();
    decoder_close(&s_dec);
    s_decoder_eof = false;
    xSemaphoreTake(s_state_lock, portMAX_DELAY);
    s_state = AUDIO_PLAYER_STOPPED;
    s_last_error[0] = '\0';
    s_sample_rate = 0;
    s_channels = 0;
    s_decoded_frames = 0;
    s_duration_ms = 0;
    s_position_base_ms = 0;
    s_played_frames = 0;
    xSemaphoreGive(s_state_lock);
    emit_state_event();
}

static void handle_select_paused_or_stopped(int index, bool paused)
{
    s_stream_requested = false;
    bt_audio_request_stream(false);
    atomic_store(&s_tx_silence, false);
    reset_ring_and_pending();
    decoder_close(&s_dec);
    s_decoder_eof = false;
    music_track_view_t tv;
    if (!load_track_metadata(index, &tv)) { fail_playback("bad_track"); return; }
    if (paused) {
        esp_err_t err = decoder_open(&s_dec, tv.path, tv.format);
        if (err != ESP_OK) { fail_playback("codec_open_failed"); return; }
        xSemaphoreTake(s_state_lock, portMAX_DELAY);
        s_state = AUDIO_PLAYER_PAUSED;
        s_last_error[0] = '\0';
        s_sample_rate = s_dec.sample_rate;
        s_channels = s_dec.channels;
        s_duration_ms = decoder_duration_ms(&s_dec);
        s_position_base_ms = 0;
        s_played_frames = 0;
        xSemaphoreGive(s_state_lock);
    } else {
        xSemaphoreTake(s_state_lock, portMAX_DELAY);
        s_state = AUDIO_PLAYER_STOPPED;
        s_last_error[0] = '\0';
        s_duration_ms = 0;
        s_position_base_ms = 0;
        s_played_frames = 0;
        xSemaphoreGive(s_state_lock);
    }
    emit_state_event();
}

static void handle_step(int delta)
{
    size_t count = music_library_count();
    if (count == 0) { emit_error_event("library_empty"); return; }
    audio_player_state_t state;
    int32_t index;
    xSemaphoreTake(s_state_lock, portMAX_DELAY);
    state = s_state;
    index = s_track_index;
    xSemaphoreGive(s_state_lock);
    int next = index < 0 ? 0 : (int)(((int64_t)index + delta + (int64_t)count) % (int64_t)count);
    if (state == AUDIO_PLAYER_PLAYING) handle_play(next);
    else handle_select_paused_or_stopped(next, state == AUDIO_PLAYER_PAUSED);
}

static void handle_seek(int position_ms)
{
    audio_player_state_t state;
    xSemaphoreTake(s_state_lock, portMAX_DELAY);
    state = s_state;
    uint32_t duration = s_duration_ms;
    xSemaphoreGive(s_state_lock);
    if ((state != AUDIO_PLAYER_PLAYING && state != AUDIO_PLAYER_PAUSED) || !s_dec.open || duration == 0) {
        emit_error_event("seek_unavailable");
        return;
    }
    uint32_t target = position_ms < 0 ? 0 : (uint32_t)position_ms;
    if (target > duration) target = duration;
    if (target >= duration) target = duration - 1;
    /* Keep the A2DP stream + encoder alive across the seek. SUSPEND/START +
     * encoder reopen + sink re-buffering were the audible stall. While the
     * ring is flushed and refilled the TX loop encodes silence. */
    if (s_stream_requested) atomic_store(&s_tx_silence, true);
    reset_ring_and_pending();
    s_decoder_eof = false;
    uint64_t target_frame = 0;
    if (!decoder_seek_to_ms(&s_dec, target, &target_frame)) {
        fail_playback("seek_failed");
        return;
    }
    xSemaphoreTake(s_state_lock, portMAX_DELAY);
    s_position_base_ms = target;
    s_played_frames = 0;
    s_decoded_frames = target_frame;
    xSemaphoreGive(s_state_lock);
    emit_state_event();
    /* If playing, the decode loop refills the ring and maybe_request_stream()
     * clears the silence as soon as APP_PCM_PREBUFFER_BYTES are available.
     * If paused, the task refills the ring while paused (no stream request). */
}

static void handle_sd_lost(void)
{
    s_stream_requested = false;
    bt_audio_request_stream(false);
    atomic_store(&s_tx_silence, false);
    reset_ring_and_pending();
    decoder_close(&s_dec);
    s_decoder_eof = false;
    xSemaphoreTake(s_state_lock, portMAX_DELAY);
    s_state = AUDIO_PLAYER_STOPPED;
    s_last_error[0] = '\0';
    s_sample_rate = 0;
    s_channels = 0;
    s_decoded_frames = 0;
    s_duration_ms = 0;
    s_position_base_ms = 0;
    s_played_frames = 0;
    xSemaphoreGive(s_state_lock);
    emit_state_event();
}

static void handle_toggle_play_pause(void)
{
    audio_player_state_t state;
    int32_t index;
    xSemaphoreTake(s_state_lock, portMAX_DELAY);
    state = s_state;
    index = s_track_index;
    xSemaphoreGive(s_state_lock);

    if (state == AUDIO_PLAYER_PLAYING) {
        handle_pause();
        return;
    }
    if (state == AUDIO_PLAYER_PAUSED) {
        handle_resume();
        return;
    }
    size_t count = music_library_count();
    if (count == 0) {
        emit_error_event("library_empty");
        return;
    }
    if (index < 0 || (size_t)index >= count) index = 0;
    handle_play((int)index);
}

static void handle_command(const player_cmd_t *cmd)
{
    switch (cmd->type) {
    case PCMD_PLAY: handle_play(cmd->value); break;
    case PCMD_PAUSE: handle_pause(); break;
    case PCMD_RESUME: handle_resume(); break;
    case PCMD_STOP: handle_stop(); break;
    case PCMD_NEXT: handle_step(1); break;
    case PCMD_PREV: handle_step(-1); break;
    case PCMD_SEEK: handle_seek(cmd->value); break;
    case PCMD_SD_LOST: handle_sd_lost(); break;
    case PCMD_TOGGLE_PLAY_PAUSE: handle_toggle_play_pause(); break;
    case PCMD_BT_LOST: {
        bool changed = false;
        xSemaphoreTake(s_state_lock, portMAX_DELAY);
        if (s_state == AUDIO_PLAYER_PLAYING) { s_state = AUDIO_PLAYER_PAUSED; changed = true; }
        xSemaphoreGive(s_state_lock);
        s_stream_requested = false;
        atomic_store(&s_tx_silence, false);
        if (changed) emit_state_event();
        break;
    }
    default: break;
    }
}

static void audio_player_task(void *arg)
{
    (void)arg;
    player_cmd_t cmd;
    for (;;) {
        /* AVRCP GetPlayStatus: keep the advertised position fresh (~4 Hz). */
        {
            static int64_t s_avrc_pos_last_us;
            int64_t now_us = esp_timer_get_time();
            if (now_us - s_avrc_pos_last_us >= 250000) {
                s_avrc_pos_last_us = now_us;
                audio_player_state_t av_state;
                uint32_t av_pos = 0;
                xSemaphoreTake(s_state_lock, portMAX_DELAY);
                av_state = s_state;
                if (s_duration_ms > 0) {
                    uint64_t pp = (uint64_t)s_position_base_ms + (s_played_frames * 1000ULL) / APP_PLAYBACK_HZ;
                    if (pp > s_duration_ms) pp = s_duration_ms;
                    av_pos = (uint32_t)pp;
                }
                xSemaphoreGive(s_state_lock);
                if (av_state != AUDIO_PLAYER_STOPPED) bt_audio_avrc_update_position(av_pos, (int)av_state);
            }
        }
        if (xQueueReceive(s_cmd_q, &cmd, 0) == pdTRUE) {
            handle_command(&cmd);
            continue;
        }
        audio_player_state_t state;
        xSemaphoreTake(s_state_lock, portMAX_DELAY);
        state = s_state;
        xSemaphoreGive(s_state_lock);

        if (state != AUDIO_PLAYER_PLAYING) {
            /* Paused after a seek / paused track select: refill the PCM ring
             * now so resuming starts from a primed buffer instead of zero.
             * Never request the A2DP stream while paused. */
            bool refill = (state == AUDIO_PLAYER_PAUSED) && s_dec.open && !s_decoder_eof &&
                          (pcm_ring_free(&s_ring) > 0) &&
                          ((s_pending_off < s_pending_bytes) ||
                           (pcm_ring_used(&s_ring) < APP_PCM_PREBUFFER_BYTES));
            if (!refill) {
                TickType_t wait = portMAX_DELAY;
                if (state == AUDIO_PLAYER_PAUSED && s_stream_requested) wait = pdMS_TO_TICKS(50);
                if (xQueueReceive(s_cmd_q, &cmd, wait) == pdTRUE) {
                    handle_command(&cmd);
                } else if (state == AUDIO_PLAYER_PAUSED && s_stream_requested &&
                           (esp_timer_get_time() - s_pause_started_us) >= (int64_t)APP_PAUSE_KEEPALIVE_MS * 1000) {
                    /* Keep-alive expired: stop encoder/stream so a long pause
                     * does not burn CPU/radio power. Resume then uses the
                     * normal CHECK_SRC_RDY -> START path. */
                    s_stream_requested = false;
                    bt_audio_request_stream(false);
                }
                continue;
            }
        }

        if (s_pending_off < s_pending_bytes) {
            size_t free_bytes = pcm_ring_free(&s_ring);
            if (free_bytes > 0) {
                size_t chunk = s_pending_bytes - s_pending_off;
                if (chunk > free_bytes) chunk = free_bytes;
                size_t wrote = pcm_ring_write(&s_ring, (const uint8_t *)s_pending_src + s_pending_off, chunk);
                s_pending_off += wrote;
                maybe_request_stream();
                if (wrote > 0) continue;
            }
            if (xQueueReceive(s_cmd_q, &cmd, pdMS_TO_TICKS(10)) == pdTRUE) handle_command(&cmd);
            continue;
        }

        if (!s_decoder_eof) {
            size_t in_frames = 0;
            int dr = decoder_read_chunk(&s_dec, &in_frames);
            if (dr == DEC_OK) {
                if (s_dec.sample_rate != 0 && s_dec.channels != 0) {
                    update_shared_sr_ch(s_dec.sample_rate, s_dec.channels);
                    if (s_dec.resampler.in_rate != s_dec.sample_rate) {
                        stereo_resampler_init(&s_dec.resampler, s_dec.sample_rate);
                    }
                }
                const int16_t *stereo_src = s_pcm_buf;
                if (s_dec.channels == 1) {
                    for (size_t i = 0; i < in_frames; i++) {
                        s_stereo_buf[i * 2] = s_pcm_buf[i];
                        s_stereo_buf[i * 2 + 1] = s_pcm_buf[i];
                    }
                    stereo_src = s_stereo_buf;
                }
                size_t out_frames = 0;
                const int16_t *out_src = NULL;
                if (s_dec.sample_rate == APP_PLAYBACK_HZ) {
                    /* 44.1 kHz pass-through: decoder output goes straight into the
                     * PCM ring (no resample, no stereo-buffer copy). */
                    out_frames = in_frames;
                    out_src = stereo_src;
                } else {
                    out_frames = stereo_resampler_process(&s_dec.resampler, stereo_src, in_frames,
                                                          s_out_buf, APP_PCM_OUT_CAP_FRAMES);
                    if (out_frames == 0 && in_frames > 1) { fail_playback("resample_error"); continue; }
                    out_src = s_out_buf;
                }
                xSemaphoreTake(s_state_lock, portMAX_DELAY);
                s_decoded_frames += in_frames;
                xSemaphoreGive(s_state_lock);
                s_pending_src = out_src;
                s_pending_bytes = out_frames * 4U;
                s_pending_off = 0;
                continue;
            }
            if (dr == DEC_EOF) {
                s_decoder_eof = true;
                uint64_t decoded;
                xSemaphoreTake(s_state_lock, portMAX_DELAY);
                decoded = s_decoded_frames;
                xSemaphoreGive(s_state_lock);
                if (decoded == 0) { fail_playback("no_audio_frames"); continue; }
                maybe_request_stream();
                continue;
            }
            fail_playback("decode_error");
            continue;
        }

        /* Decoder reached EOF, all decoded bytes are in the ring. */
        if (pcm_ring_used(&s_ring) == 0) {
            xSemaphoreTake(s_state_lock, portMAX_DELAY);
            int32_t finished = s_track_index;
            xSemaphoreGive(s_state_lock);
            cJSON *d = cJSON_CreateObject();
            cJSON_AddNumberToObject(d, "track_index", finished);
            protocol_emit_event("track_end", d);
            size_t count = music_library_count();
            if (count == 0) { handle_stop(); }
            else { handle_play((int)(((int64_t)finished + 1 + (int64_t)count) % (int64_t)count)); }
            continue;
        }
        if (xQueueReceive(s_cmd_q, &cmd, pdMS_TO_TICKS(20)) == pdTRUE) handle_command(&cmd);
    }
}

static esp_err_t post_command(uint8_t type, int value)
{
    if (s_cmd_q == NULL) return ESP_ERR_INVALID_STATE;
    player_cmd_t cmd = { .type = type, .value = value };
    return xQueueSend(s_cmd_q, &cmd, 0) == pdTRUE ? ESP_OK : ESP_ERR_TIMEOUT;
}

esp_err_t audio_player_init(void)
{
    audio_player_restore_volume();
    s_state_lock = xSemaphoreCreateMutex();
    s_cmd_q = xQueueCreate(8, sizeof(player_cmd_t));
    if (s_state_lock == NULL || s_cmd_q == NULL) return ESP_ERR_NO_MEM;
    s_ring_mem = alloc_psram(APP_PCM_RING_BYTES);
    s_wav_scratch = alloc_psram(APP_WAV_SCRATCH_BYTES);
    s_pcm_buf = alloc_psram(APP_CODEC_IN_MAX_FRAMES * 2U * sizeof(int16_t));
    s_stereo_buf = alloc_psram(APP_CODEC_IN_MAX_FRAMES * 2U * sizeof(int16_t));
    s_out_buf = alloc_psram(APP_PCM_OUT_CAP_FRAMES * 2U * sizeof(int16_t));
    if (!s_ring_mem || !s_wav_scratch || !s_pcm_buf || !s_stereo_buf || !s_out_buf) {
        ESP_LOGE(TAG, "audio buffers allocation failed");
        return ESP_ERR_NO_MEM;
    }
    esp_err_t err = pcm_ring_init(&s_ring, s_ring_mem, APP_PCM_RING_BYTES);
    if (err != ESP_OK) return err;
    /* Pin to core 0: the decoder/FLAC path must not time-slice against the
     * core-1 A2DP AAC encoder (PIE coprocessor lives only on core 1). */
    BaseType_t ok = xTaskCreatePinnedToCore(audio_player_task, "audio_player", APP_PLAYER_TASK_STACK, NULL,
                                APP_PLAYER_TASK_PRIO, &s_task, 0);
    if (ok != pdPASS) return ESP_ERR_NO_MEM;
    ESP_LOGI(TAG, "audio player ready; ring=%u KiB prebuffer=%u KiB",
             (unsigned)(APP_PCM_RING_BYTES / 1024), (unsigned)(APP_PCM_PREBUFFER_BYTES / 1024));
    return ESP_OK;
}

esp_err_t audio_player_play(int track_index)
{
    size_t count = music_library_count();
    if (count == 0) return ESP_ERR_INVALID_STATE;
    if (track_index < 0) {
        audio_player_status_t st; audio_player_get_status(&st);
        track_index = st.track_index;
        if (track_index < 0) track_index = 0;
    }
    if ((size_t)track_index >= count) return ESP_ERR_INVALID_ARG;
    return post_command(PCMD_PLAY, track_index);
}

esp_err_t audio_player_pause(void)
{
    audio_player_status_t st; audio_player_get_status(&st);
    if (st.state != AUDIO_PLAYER_PLAYING) return ESP_ERR_INVALID_STATE;
    return post_command(PCMD_PAUSE, 0);
}

esp_err_t audio_player_toggle_play_pause(void)
{
    if (s_cmd_q == NULL) return ESP_ERR_INVALID_STATE;
    return post_command(PCMD_TOGGLE_PLAY_PAUSE, 0);
}

esp_err_t audio_player_resume(void)
{
    audio_player_status_t st; audio_player_get_status(&st);
    if (st.state != AUDIO_PLAYER_PAUSED) return ESP_ERR_INVALID_STATE;
    return post_command(PCMD_RESUME, 0);
}

esp_err_t audio_player_stop(void) { return post_command(PCMD_STOP, 0); }

esp_err_t audio_player_seek(uint32_t position_ms)
{
    if (s_cmd_q == NULL) return ESP_ERR_INVALID_STATE;
    audio_player_status_t st;
    audio_player_get_status(&st);
    if (st.state != AUDIO_PLAYER_PLAYING && st.state != AUDIO_PLAYER_PAUSED) return ESP_ERR_INVALID_STATE;
    if (position_ms > (uint32_t)INT32_MAX) return ESP_ERR_INVALID_ARG;
    return post_command(PCMD_SEEK, (int)position_ms);
}

esp_err_t audio_player_next(void)
{
    if (music_library_count() == 0) return ESP_ERR_INVALID_STATE;
    return post_command(PCMD_NEXT, 0);
}

esp_err_t audio_player_prev(void)
{
    if (music_library_count() == 0) return ESP_ERR_INVALID_STATE;
    return post_command(PCMD_PREV, 0);
}

esp_err_t audio_player_set_volume(int volume)
{
    if (volume < 0) volume = 0;
    if (volume > 100) volume = 100;
    atomic_store(&s_volume, volume);
    bt_audio_notify_local_volume(volume);   /* AVRCP TG absolute-volume notify */
    return ESP_OK;
}

/* Persist the current volume to NVS. Called on a volume-command completion
 * and when the touch volume slider is released. Do NOT call this per
 * VALUE_CHANGED: a flash commit during a drag stalls LVGL/USB/audio and
 * wears the flash. */
esp_err_t audio_player_persist_volume(void)
{
    static int s_persisted = -1;
    int vol = atomic_load(&s_volume);
    if (vol == s_persisted) return ESP_OK;
    esp_err_t err = settings_store_set_volume(vol);
    if (err == ESP_OK) s_persisted = vol;
    return err;
}

void audio_player_restore_volume(void)
{
    int saved = 0;
    if (settings_store_get_volume(&saved) == ESP_OK) {
        atomic_store(&s_volume, saved);
        (void)audio_player_persist_volume();
        ESP_LOGI(TAG, "restored volume=%d from NVS", saved);
    }
}

void audio_player_get_status(audio_player_status_t *out)
{
    if (out == NULL) return;
    memset(out, 0, sizeof(*out));
    xSemaphoreTake(s_state_lock, portMAX_DELAY);
    out->state = s_state;
    out->track_index = s_track_index;
    snprintf(out->title, sizeof(out->title), "%s", s_title);
    snprintf(out->path, sizeof(out->path), "%s", s_path);
    snprintf(out->format, sizeof(out->format), "%s", s_format);
    out->sample_rate = s_sample_rate;
    out->channels = s_channels;
    out->decoded_frames = s_decoded_frames;
    snprintf(out->last_error, sizeof(out->last_error), "%s", s_last_error);
    xSemaphoreGive(s_state_lock);
    xSemaphoreTake(s_state_lock, portMAX_DELAY);
    uint64_t pos_ms = (uint64_t)s_position_base_ms + (s_played_frames * 1000ULL) / APP_PLAYBACK_HZ;
    if (s_duration_ms > 0 && pos_ms > s_duration_ms) pos_ms = s_duration_ms;
    out->position_ms = (uint32_t)pos_ms;
    out->duration_ms = s_duration_ms;
    xSemaphoreGive(s_state_lock);
    out->volume = atomic_load(&s_volume);
    out->buffer_capacity = APP_PCM_RING_BYTES;
    out->prebuffer_bytes = APP_PCM_PREBUFFER_BYTES;
    out->buffer_bytes = pcm_ring_used(&s_ring);
}

size_t audio_player_pcm_read(void *dst, size_t max_len, uint32_t timeout_ms)
{
    if (dst == NULL || max_len == 0) return 0;
    unsigned gen = atomic_load(&s_stream_gen);
    size_t n = pcm_ring_read(&s_ring, dst, max_len, timeout_ms);
    if (n >= 4U && s_state_lock != NULL) {
        xSemaphoreTake(s_state_lock, portMAX_DELAY);
        /* Drop a read that raced with a ring reset/seek: its frames belong to
         * the old position, not the new one. */
        if (atomic_load(&s_stream_gen) == gen) {
            s_played_frames += n / 4U; /* output is 16-bit stereo = 4 bytes per frame */
        }
        xSemaphoreGive(s_state_lock);
    }
    int vol = atomic_load(&s_volume);
    if (n >= 2 && vol != 100) {
        int16_t *pcm = (int16_t *)dst;
        size_t samples = n / 2U;
        for (size_t i = 0; i < samples; i++) {
            pcm[i] = (int16_t)(((int32_t)pcm[i] * vol) / 100);
        }
    }
    return n;
}

void audio_player_notify_bt_disconnected(void)
{
    if (s_cmd_q == NULL) return;
    player_cmd_t cmd = { .type = PCMD_BT_LOST, .value = 0 };
    (void)xQueueSend(s_cmd_q, &cmd, 0);
}

void audio_player_notify_sd_lost(void)
{
    if (s_cmd_q == NULL) return;
    player_cmd_t cmd = { .type = PCMD_SD_LOST, .value = 0 };
    (void)xQueueSend(s_cmd_q, &cmd, 0);
}

bool audio_player_decoder_is_open(void)
{
    return atomic_load(&s_dec_is_open);
}

bool audio_player_tx_should_silence(void)
{
    return atomic_load(&s_tx_silence);
}
