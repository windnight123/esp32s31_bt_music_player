#include "settings_store.h"
#include <stdio.h>
#include <string.h>
#include <strings.h>
#include "esp_log.h"
#include "nvs.h"
#include "nvs_flash.h"

static const char *TAG = "settings";
#define NS "music_player"
#define K_VOL   "volume"
#define K_CODEC "codec"
#define K_DEV   "bt_devs"
#define K_LAST  "bt_last"
#define MAX_DEV 12

static bool s_ready;

esp_err_t settings_store_init(void)
{
    s_ready = true;
    return ESP_OK;
}

esp_err_t settings_store_get_volume(int *out)
{
    if (out == NULL) return ESP_ERR_INVALID_ARG;
    nvs_handle_t h;
    esp_err_t err = nvs_open(NS, NVS_READONLY, &h);
    if (err != ESP_OK) return err;
    uint8_t v = 0;
    err = nvs_get_u8(h, K_VOL, &v);
    nvs_close(h);
    if (err == ESP_ERR_NVS_NOT_FOUND) return ESP_ERR_NOT_FOUND;
    if (err != ESP_OK) return err;
    if (v > 100) v = 100;
    *out = (int)v;
    return ESP_OK;
}

esp_err_t settings_store_set_volume(int volume)
{
    if (volume < 0) volume = 0;
    if (volume > 100) volume = 100;
    nvs_handle_t h;
    esp_err_t err = nvs_open(NS, NVS_READWRITE, &h);
    if (err != ESP_OK) return err;
    err = nvs_set_u8(h, K_VOL, (uint8_t)volume);
    if (err == ESP_OK) err = nvs_commit(h);
    nvs_close(h);
    return err;
}

esp_err_t settings_store_get_codec(char *buf, size_t buf_len)
{
    if (buf == NULL || buf_len == 0) return ESP_ERR_INVALID_ARG;
    buf[0] = '\0';
    nvs_handle_t h;
    esp_err_t err = nvs_open(NS, NVS_READONLY, &h);
    if (err != ESP_OK) return err;
    size_t len = buf_len;
    err = nvs_get_str(h, K_CODEC, buf, &len);
    nvs_close(h);
    if (err == ESP_ERR_NVS_NOT_FOUND) return ESP_ERR_NOT_FOUND;
    return err;
}

esp_err_t settings_store_set_codec(const char *name)
{
    if (name == NULL) return ESP_ERR_INVALID_ARG;
    nvs_handle_t h;
    esp_err_t err = nvs_open(NS, NVS_READWRITE, &h);
    if (err != ESP_OK) return err;
    err = nvs_set_str(h, K_CODEC, name);
    if (err == ESP_OK) err = nvs_commit(h);
    nvs_close(h);
    return err;
}

/* Stored blob format: repeated { char addr[18]; char name[128]; } fixed-size
 * records (settings_bt_device_t). Simple, stable and easy to validate. */
static bool valid_record(const settings_bt_device_t *d)
{
    if (d->address[0] == '\0') return false;
    /* Address must look like XX:XX:XX:XX:XX:XX */
    if (strlen(d->address) != 17) return false;
    for (int i = 0; i < 17; i++) {
        char c = d->address[i];
        if (i % 3 == 2) { if (c != ':') return false; }
        else if (!((c >= '0' && c <= '9') || (c >= 'A' && c <= 'F') || (c >= 'a' && c <= 'f'))) return false;
    }
    return true;
}

int settings_store_get_devices(settings_bt_device_t *out, int max_count)
{
    if (out == NULL || max_count <= 0) return 0;
    nvs_handle_t h;
    if (nvs_open(NS, NVS_READONLY, &h) != ESP_OK) return 0;
    size_t sz = sizeof(settings_bt_device_t) * (size_t)MAX_DEV;
    settings_bt_device_t tmp[MAX_DEV];
    memset(tmp, 0, sizeof(tmp));
    esp_err_t err = nvs_get_blob(h, K_DEV, tmp, &sz);
    nvs_close(h);
    if (err != ESP_OK) return 0;
    int total = (int)(sz / sizeof(settings_bt_device_t));
    if (total > MAX_DEV) total = MAX_DEV;
    int n = 0;
    for (int i = 0; i < total && n < max_count; i++) {
        if (!valid_record(&tmp[i])) continue;
        tmp[i].name[sizeof(tmp[i].name) - 1] = '\0';
        out[n++] = tmp[i];
    }
    return n;
}

esp_err_t settings_store_remember_device(const char *address, const char *name)
{
    settings_bt_device_t rec;
    memset(&rec, 0, sizeof(rec));
    if (address != NULL) snprintf(rec.address, sizeof(rec.address), "%s", address);
    if (!valid_record(&rec)) return ESP_ERR_INVALID_ARG;
    if (name != NULL) snprintf(rec.name, sizeof(rec.name), "%s", name);

    settings_bt_device_t list[MAX_DEV];
    int n = settings_store_get_devices(list, MAX_DEV);
    int found = -1;
    for (int i = 0; i < n; i++) {
        if (strcasecmp(list[i].address, rec.address) == 0) { found = i; break; }
    }
    if (found >= 0) {
        /* Move to front, update name if a real one is provided. */
        settings_bt_device_t prev = list[found];
        if (rec.name[0]) snprintf(prev.name, sizeof(prev.name), "%s", rec.name);
        for (int i = found; i > 0; i--) list[i] = list[i - 1];
        list[0] = prev;
    } else {
        if (n < MAX_DEV) n++;
        for (int i = n - 1; i > 0; i--) list[i] = list[i - 1];
        list[0] = rec;
        /* Keep placeholder names empty instead of garbage. */
    }
    nvs_handle_t h;
    esp_err_t err = nvs_open(NS, NVS_READWRITE, &h);
    if (err != ESP_OK) return err;
    err = nvs_set_blob(h, K_DEV, list, sizeof(settings_bt_device_t) * (size_t)n);
    if (err == ESP_OK) err = nvs_commit(h);
    nvs_close(h);
    return err;
}

esp_err_t settings_store_get_last_device(char *addr, size_t len)
{
    if (addr == NULL || len == 0) return ESP_ERR_INVALID_ARG;
    addr[0] = '\0';
    nvs_handle_t h;
    esp_err_t err = nvs_open(NS, NVS_READONLY, &h);
    if (err != ESP_OK) return err;
    size_t l = len;
    err = nvs_get_str(h, K_LAST, addr, &l);
    nvs_close(h);
    return err;
}

esp_err_t settings_store_set_last_device(const char *addr)
{
    if (addr == NULL) return ESP_ERR_INVALID_ARG;
    nvs_handle_t h;
    esp_err_t err = nvs_open(NS, NVS_READWRITE, &h);
    if (err != ESP_OK) return err;
    err = nvs_set_str(h, K_LAST, addr);
    if (err == ESP_OK) err = nvs_commit(h);
    nvs_close(h);
    return err;
}
