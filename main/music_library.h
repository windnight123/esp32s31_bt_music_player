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
    MUSIC_FORMAT_UNKNOWN = 0,
    MUSIC_FORMAT_MP3,
    MUSIC_FORMAT_FLAC,
    MUSIC_FORMAT_WAV,
} music_format_t;

typedef struct {
    bool mounted;
    size_t track_count;
    uint64_t total_bytes;
    uint64_t free_bytes;
    uint32_t mount_khz;
    char error_code[32];
} music_library_status_t;

typedef struct {
    char title[256];
    char path[APP_TRACK_PATH_MAX];
    uint32_t size;
    music_format_t format;
} music_track_view_t;

esp_err_t music_library_init(void);
esp_err_t music_library_rescan(void);
void music_library_get_status(music_library_status_t *out);
size_t music_library_count(void);
bool music_library_get_track(size_t index, music_track_view_t *out);
bool music_library_copy_path(size_t index, char *path, size_t path_size, music_format_t *format);
const char *music_format_name(music_format_t fmt);

#ifdef __cplusplus
}
#endif
