#include "music_library.h"
#include <dirent.h>
#include <errno.h>
#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>
#include "esp_log.h"
#include "esp_vfs_fat.h"
#include "sdmmc_cmd.h"
#include "driver/sdmmc_host.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/semphr.h"
#include "esp_timer.h"
#include "cJSON.h"
#include "audio_player.h"
#include "protocol.h"

static const char *TAG = "music_lib";
#define SCAN_MAX_DEPTH 5

typedef struct {
    char title[256];
    char path[APP_TRACK_PATH_MAX];
    uint32_t size;
    music_format_t format;
} track_entry_t;

static SemaphoreHandle_t s_lock;
static SemaphoreHandle_t s_io_lock;
static TaskHandle_t s_monitor_task;
static uint64_t s_total_bytes;
static uint64_t s_free_bytes;
static track_entry_t *s_tracks;
static size_t s_count;
static bool s_mounted;
static sdmmc_card_t *s_card;
static uint32_t s_mount_khz;
static char s_error_code[32] = "sd_not_mounted";

static music_format_t format_from_name(const char *name)
{
    const char *dot = strrchr(name, '.');
    if (dot == NULL) return MUSIC_FORMAT_UNKNOWN;
    if (strcasecmp(dot, ".mp3") == 0) return MUSIC_FORMAT_MP3;
    if (strcasecmp(dot, ".flac") == 0) return MUSIC_FORMAT_FLAC;
    if (strcasecmp(dot, ".wav") == 0) return MUSIC_FORMAT_WAV;
    return MUSIC_FORMAT_UNKNOWN;
}

const char *music_format_name(music_format_t fmt)
{
    switch (fmt) {
    case MUSIC_FORMAT_MP3: return "mp3";
    case MUSIC_FORMAT_FLAC: return "flac";
    case MUSIC_FORMAT_WAV: return "wav";
    default: return "unknown";
    }
}

static void copy_title(const char *name, char *out, size_t out_size)
{
    const char *dot = strrchr(name, '.');
    size_t n = dot == NULL ? strlen(name) : (size_t)(dot - name);
    if (n >= out_size) n = out_size - 1;
    memcpy(out, name, n);
    out[n] = '\0';
}

typedef struct {
    track_entry_t *items;
    size_t count;
    bool limit_hit;
} scan_result_t;

static void scan_dir(const char *dir_path, int depth, scan_result_t *res)
{
    if (depth > SCAN_MAX_DEPTH || res->count >= APP_MAX_TRACKS) return;
    DIR *dir = opendir(dir_path);
    if (dir == NULL) return;
    struct dirent *ent;
    while ((ent = readdir(dir)) != NULL) {
        if (res->count >= APP_MAX_TRACKS) { res->limit_hit = true; break; }
        if (ent->d_name[0] == '.') continue;
        if (strcasecmp(ent->d_name, "System Volume Information") == 0) continue;
        if (strcasecmp(ent->d_name, "$RECYCLE.BIN") == 0) continue;
        char child[APP_TRACK_PATH_MAX];
        int n = snprintf(child, sizeof(child), "%s/%s", dir_path, ent->d_name);
        if (n <= 0 || (size_t)n >= sizeof(child)) continue;
        struct stat st;
        if (stat(child, &st) != 0) continue;
        if (S_ISDIR(st.st_mode)) {
            scan_dir(child, depth + 1, res);
            continue;
        }
        music_format_t fmt = format_from_name(ent->d_name);
        if (fmt == MUSIC_FORMAT_UNKNOWN || !S_ISREG(st.st_mode)) continue;
        track_entry_t *t = &res->items[res->count];
        memset(t, 0, sizeof(*t));
        snprintf(t->path, sizeof(t->path), "%s", child);
        copy_title(ent->d_name, t->title, sizeof(t->title));
        t->size = st.st_size > 0 ? (uint32_t)st.st_size : 0;
        t->format = fmt;
        res->count++;
    }
    closedir(dir);
}

static int track_compare(const void *a, const void *b)
{
    const track_entry_t *ta = (const track_entry_t *)a;
    const track_entry_t *tb = (const track_entry_t *)b;
    int c = strcasecmp(ta->title, tb->title);
    return c != 0 ? c : strcasecmp(ta->path, tb->path);
}

static esp_err_t try_mount_at(uint32_t khz)
{
    esp_vfs_fat_sdmmc_mount_config_t mount_cfg = {
        .format_if_mount_failed = false,
        .max_files = APP_SD_MAX_FILES,
        .allocation_unit_size = 16 * 1024,
    };
    sdmmc_host_t host = SDMMC_HOST_DEFAULT();
    host.max_freq_khz = khz;
    sdmmc_slot_config_t slot = SDMMC_SLOT_CONFIG_DEFAULT();
    slot.width = APP_SD_BUS_WIDTH;
    slot.flags |= SDMMC_SLOT_FLAG_INTERNAL_PULLUP;
    s_card = NULL;
    esp_err_t err = esp_vfs_fat_sdmmc_mount(APP_SD_MOUNT_POINT, &host, &slot, &mount_cfg, &s_card);
    if (err == ESP_OK) {
        s_mounted = true;
        s_mount_khz = khz;
        s_error_code[0] = '\0';
        ESP_LOGI(TAG, "mounted microSD at %" PRIu32 " kHz, width=%d", khz, APP_SD_BUS_WIDTH);
        sdmmc_card_print_info(stdout, s_card);
    } else {
        s_card = NULL;
        sdmmc_host_deinit();
    }
    return err;
}

static esp_err_t mount_card(void)
{
    esp_err_t err = try_mount_at(APP_SD_FREQ_HS_KHZ);
    if (err == ESP_OK) return ESP_OK;
    ESP_LOGW(TAG, "mount at %d kHz failed: %s; retrying at %d kHz",
             APP_SD_FREQ_HS_KHZ, esp_err_to_name(err), APP_SD_FREQ_FALLBACK_KHZ);
    err = try_mount_at(APP_SD_FREQ_FALLBACK_KHZ);
    if (err != ESP_OK) {
        s_mounted = false;
        snprintf(s_error_code, sizeof(s_error_code),
                 err == ESP_FAIL ? "sd_fs_unrecognized" : "sd_mount_failed");
        ESP_LOGE(TAG, "microSD mount failed: %s (FAT32 required; no formatting attempted)", esp_err_to_name(err));
    }
    return err;
}

static esp_err_t scan_and_publish(void)
{
    track_entry_t *items = calloc(APP_MAX_TRACKS, sizeof(track_entry_t));
    if (items == NULL) {
        snprintf(s_error_code, sizeof(s_error_code), "out_of_memory");
        return ESP_ERR_NO_MEM;
    }
    scan_result_t res = { .items = items, .count = 0, .limit_hit = false };
    scan_dir(APP_SD_MOUNT_POINT, 0, &res);
    qsort(items, res.count, sizeof(track_entry_t), track_compare);
    xSemaphoreTake(s_lock, portMAX_DELAY);
    track_entry_t *old = s_tracks;
    s_tracks = items;
    s_count = res.count;
    xSemaphoreGive(s_lock);
    free(old);
    if (!res.limit_hit) s_error_code[0] = '\0';
    ESP_LOGI(TAG, "scan complete: %u playable files%s", (unsigned)res.count,
             res.limit_hit ? " (limit reached)" : "");
    uint64_t total = 0, freeb = 0;
    if (esp_vfs_fat_info(APP_SD_MOUNT_POINT, &total, &freeb) == ESP_OK) {
        s_total_bytes = total;
        s_free_bytes = freeb;
    }
    return ESP_OK;
}

static void clear_library_tracks(void)
{
    track_entry_t *old = NULL;
    xSemaphoreTake(s_lock, portMAX_DELAY);
    old = s_tracks; s_tracks = NULL; s_count = 0;
    xSemaphoreGive(s_lock);
    free(old);
}

static void emit_sd_state(bool mounted, const char *reason)
{
    cJSON *d = cJSON_CreateObject();
    cJSON_AddBoolToObject(d, "mounted", mounted);
    cJSON_AddStringToObject(d, "reason", reason ? reason : "");
    music_library_status_t st; music_library_get_status(&st);
    cJSON_AddNumberToObject(d, "track_count", (double)st.track_count);
    cJSON_AddStringToObject(d, "error_code", st.error_code);
    protocol_emit_event("sd_state", d);
}

/* Caller holds s_io_lock. Closes the player's file before tearing down VFS/host;
 * this API frees the sdmmc_card_t and deinitializes the SDMMC host. */
static void unmount_card_and_clear(bool notify_player, const char *reason)
{
    if (notify_player && audio_player_decoder_is_open()) {
        audio_player_notify_sd_lost();
        for (int i = 0; i < 100 && audio_player_decoder_is_open(); i++) vTaskDelay(pdMS_TO_TICKS(10));
    } else if (notify_player) {
        audio_player_notify_sd_lost(); /* clears paused/error state and stops any stream request */
    }
    if (s_mounted && s_card != NULL) {
        esp_err_t err = esp_vfs_fat_sdcard_unmount(APP_SD_MOUNT_POINT, s_card);
        if (err != ESP_OK) ESP_LOGW(TAG, "microSD unmount failed: %s", esp_err_to_name(err));
    }
    s_card = NULL;
    s_mounted = false;
    s_mount_khz = 0;
    s_total_bytes = 0; s_free_bytes = 0;
    clear_library_tracks();
    snprintf(s_error_code, sizeof(s_error_code), "%s", reason ? reason : "sd_removed");
}

static void sd_hotplug_task(void *arg)
{
    (void)arg;
    int probe_fail_streak = 0;
    TickType_t last_mount_try = 0;
    for (;;) {
        vTaskDelay(pdMS_TO_TICKS(500));
        bool changed = false, mounted_now = false;
        const char *reason = "";
        xSemaphoreTake(s_io_lock, portMAX_DELAY);
        if (s_mounted) {
            esp_err_t ps = s_card != NULL ? sdmmc_get_status(s_card) : ESP_FAIL;
            if (ps == ESP_OK) {
                probe_fail_streak = 0;
            } else if (++probe_fail_streak >= 2) {
                probe_fail_streak = 0;
                ESP_LOGW(TAG, "microSD removed or not responding (%s); unmounting", esp_err_to_name(ps));
                unmount_card_and_clear(true, "sd_removed");
                changed = true; mounted_now = false; reason = "sd_removed";
            }
        } else {
            TickType_t now = xTaskGetTickCount();
            if (now - last_mount_try >= pdMS_TO_TICKS(1000)) {
                last_mount_try = now;
                esp_err_t err = mount_card();
                if (err == ESP_OK) {
                    esp_err_t se = scan_and_publish();
                    if (se != ESP_OK) {
                        unmount_card_and_clear(false, "sd_scan_failed");
                    } else {
                        changed = true; mounted_now = true; reason = "sd_inserted";
                        probe_fail_streak = 0;
                    }
                }
            }
        }
        xSemaphoreGive(s_io_lock);
        if (changed) emit_sd_state(mounted_now, reason);
    }
}

esp_err_t music_library_init(void)
{
    s_lock = xSemaphoreCreateMutex();
    s_io_lock = xSemaphoreCreateMutex();
    if (s_lock == NULL || s_io_lock == NULL) return ESP_ERR_NO_MEM;
    xSemaphoreTake(s_io_lock, portMAX_DELAY);
    esp_err_t err = mount_card();
    if (err == ESP_OK) err = scan_and_publish();
    xSemaphoreGive(s_io_lock);
    if (xTaskCreatePinnedToCore(sd_hotplug_task, "sd_hotplug", 6144, NULL, 2, &s_monitor_task, 0) != pdPASS) {
        ESP_LOGE(TAG, "hotplug monitor task create failed");
    }
    return ESP_OK; /* boot stays usable without a card; monitor retries */
}

esp_err_t music_library_rescan(void)
{
    if (s_lock == NULL || s_io_lock == NULL) return ESP_ERR_INVALID_STATE;
    xSemaphoreTake(s_io_lock, portMAX_DELAY);
    if (s_mounted && s_card != NULL && sdmmc_get_status(s_card) != ESP_OK) {
        unmount_card_and_clear(true, "sd_removed");
        emit_sd_state(false, "sd_removed");
    }
    esp_err_t err = ESP_OK;
    if (!s_mounted) {
        err = mount_card();
        if (err != ESP_OK) { xSemaphoreGive(s_io_lock); return err; }
    }
    err = scan_and_publish();
    xSemaphoreGive(s_io_lock);
    return err;
}

void music_library_get_status(music_library_status_t *out)
{
    if (out == NULL) return;
    memset(out, 0, sizeof(*out));
    if (s_lock != NULL) xSemaphoreTake(s_lock, portMAX_DELAY);
    out->mounted = s_mounted;
    out->track_count = s_count;
    out->mount_khz = s_mount_khz;
    snprintf(out->error_code, sizeof(out->error_code), "%s", s_error_code);
    if (s_lock != NULL) xSemaphoreGive(s_lock);
    out->total_bytes = s_total_bytes;
    out->free_bytes = s_free_bytes;
}

size_t music_library_count(void)
{
    if (s_lock == NULL) return 0;
    xSemaphoreTake(s_lock, portMAX_DELAY);
    size_t n = s_count;
    xSemaphoreGive(s_lock);
    return n;
}

bool music_library_get_track(size_t index, music_track_view_t *out)
{
    if (out == NULL || s_lock == NULL) return false;
    bool ok = false;
    xSemaphoreTake(s_lock, portMAX_DELAY);
    if (index < s_count) {
        memset(out, 0, sizeof(*out));
        snprintf(out->title, sizeof(out->title), "%s", s_tracks[index].title);
        snprintf(out->path, sizeof(out->path), "%s", s_tracks[index].path);
        out->size = s_tracks[index].size;
        out->format = s_tracks[index].format;
        ok = true;
    }
    xSemaphoreGive(s_lock);
    return ok;
}

bool music_library_copy_path(size_t index, char *path, size_t path_size, music_format_t *format)
{
    if (path == NULL || path_size == 0 || s_lock == NULL) return false;
    bool ok = false;
    xSemaphoreTake(s_lock, portMAX_DELAY);
    if (index < s_count) {
        snprintf(path, path_size, "%s", s_tracks[index].path);
        if (format != NULL) *format = s_tracks[index].format;
        ok = true;
    }
    xSemaphoreGive(s_lock);
    return ok;
}
