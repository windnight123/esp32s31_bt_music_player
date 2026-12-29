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
    AUDIO_PLAYER_STOPPED = 0,
    AUDIO_PLAYER_PLAYING,
    AUDIO_PLAYER_PAUSED,
    AUDIO_PLAYER_ERROR,
} audio_player_state_t;

typedef struct {
    audio_player_state_t state;
    int32_t track_index;
    char title[256];
    char path[APP_TRACK_PATH_MAX];
    char format[8];
    uint32_t sample_rate;
    uint32_t channels;
    int volume;
    size_t buffer_bytes;
    size_t buffer_capacity;
    size_t prebuffer_bytes;
    uint64_t decoded_frames;
    uint32_t position_ms;
    uint32_t duration_ms;
    char last_error[48];
} audio_player_status_t;

esp_err_t audio_player_init(void);
esp_err_t audio_player_play(int track_index);
esp_err_t audio_player_pause(void);
esp_err_t audio_player_resume(void);
/* Queues one play/pause toggle for the IO43 key. Executed in the player task:
 * playing -> pause, paused -> resume, stopped/error -> play current (or first) track. */
esp_err_t audio_player_toggle_play_pause(void);
esp_err_t audio_player_stop(void);
esp_err_t audio_player_seek(uint32_t position_ms);
esp_err_t audio_player_next(void);
esp_err_t audio_player_prev(void);
esp_err_t audio_player_set_volume(int volume);
/* Commit the (already-applied) volume to NVS once, e.g. on slider release or
 * after a volume protocol command. Not for every VALUE_CHANGED event. */
esp_err_t audio_player_persist_volume(void);
/* Restores saved volume from NVS; called by audio_player_init(). */
void audio_player_restore_volume(void);
void audio_player_get_status(audio_player_status_t *out);
const char *audio_player_state_name(audio_player_state_t state);

/* Called only by the A2DP source data callback. Applies the current volume. */
size_t audio_player_pcm_read(void *dst, size_t max_len, uint32_t timeout_ms);
/* True while the paused/seek keep-alive wants silence: the A2DP TX loop must
 * feed zero PCM instead of reading the ring (ring data + position freeze). */
bool audio_player_tx_should_silence(void);
/* Called from the Bluetooth manager task when the A2DP link drops. */
void audio_player_notify_bt_disconnected(void);
/* Called by the microSD hot-plug monitor before unmounting the card. */
void audio_player_notify_sd_lost(void);
bool audio_player_decoder_is_open(void);

#ifdef __cplusplus
}
#endif
