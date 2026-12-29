#include "status_led.h"
#include <stdatomic.h>
#include <string.h>
#include "board_config.h"
#include "audio_player.h"
#include "bt_audio.h"
#include "music_library.h"
#include "driver/rmt_encoder.h"
#include "driver/rmt_tx.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

static const char *TAG = "status_led";

/* WS2812 timing from the WeAct ESP32-S31-A vendor example (10 MHz RMT tick):
 * T0H 0.3 us, T0L 0.9 us, T1H 0.9 us, T1L 0.3 us. One LED = 24 bits = 48 symbols. */
#define LED_RMT_RESOLUTION_HZ 10000000
#define LED_T0H_TICKS 3
#define LED_T0L_TICKS 9
#define LED_T1H_TICKS 9
#define LED_T1L_TICKS 3

static rmt_channel_handle_t s_tx_chan;
static rmt_encoder_handle_t s_bytes_encoder;
static TaskHandle_t s_task;
static uint8_t s_grb[3];
static uint8_t s_last_grb[3];
static atomic_int s_mode;      /* 0 solid, 1 slow, 2 fast */
static atomic_int s_color;     /* 0 red, 1 green */
static atomic_bool s_lit;
static atomic_uint s_tx_errors;
static atomic_bool s_initialized;

static esp_err_t led_hw_init(void)
{
    rmt_tx_channel_config_t chan_cfg = {
        .clk_src = RMT_CLK_SRC_DEFAULT,
        .gpio_num = APP_STATUS_LED_GPIO,
        .mem_block_symbols = 48,
        .resolution_hz = LED_RMT_RESOLUTION_HZ,
        .trans_queue_depth = 4,
        .flags.invert_out = false,
        .flags.with_dma = false,
    };
    esp_err_t err = rmt_new_tx_channel(&chan_cfg, &s_tx_chan);
    if (err != ESP_OK) return err;
    rmt_bytes_encoder_config_t enc_cfg = {
        .bit0 = { .level0 = 1, .duration0 = LED_T0H_TICKS, .level1 = 0, .duration1 = LED_T0L_TICKS },
        .bit1 = { .level0 = 1, .duration0 = LED_T1H_TICKS, .level1 = 0, .duration1 = LED_T1L_TICKS },
        .flags.msb_first = 1,
    };
    err = rmt_new_bytes_encoder(&enc_cfg, &s_bytes_encoder);
    if (err != ESP_OK) return err;
    return rmt_enable(s_tx_chan);
}

static esp_err_t led_send(const uint8_t grb[3])
{
    rmt_transmit_config_t tx_cfg = { .loop_count = 0, .flags.eot_level = 0 };
    esp_err_t err = rmt_transmit(s_tx_chan, s_bytes_encoder, grb, 3, &tx_cfg);
    if (err == ESP_OK) err = rmt_tx_wait_all_done(s_tx_chan, 100);
    if (err != ESP_OK) atomic_fetch_add(&s_tx_errors, 1);
    return err;
}

static void status_led_task(void *arg)
{
    (void)arg;
    memset(s_last_grb, 0xFF, sizeof(s_last_grb)); /* force first write */
    for (;;) {
        music_library_status_t lib; music_library_get_status(&lib);
        bt_audio_status_t bt; bt_audio_get_status(&bt);
        audio_player_status_t ap; audio_player_get_status(&ap);
        bool connected = bt.conn_state == BT_CONN_CONNECTED;
        bool playing = connected && ap.state == AUDIO_PLAYER_PLAYING;
        int mode = !connected ? 2 : (!playing ? 1 : 0); /* 2 fast, 1 slow, 0 solid */
        bool lit = true;
        if (mode == 2) lit = ((esp_log_timestamp() / APP_STATUS_LED_FAST_HALF_MS) % 2U) == 0U;
        else if (mode == 1) lit = ((esp_log_timestamp() / APP_STATUS_LED_SLOW_HALF_MS) % 2U) == 0U;
        uint8_t r = lib.mounted ? 0U : APP_STATUS_LED_BRIGHTNESS;
        uint8_t g = lib.mounted ? APP_STATUS_LED_BRIGHTNESS : 0U;
        if (!lit) { r = 0; g = 0; }
        /* WS2812 wire order is GRB. */
        s_grb[0] = g; s_grb[1] = r; s_grb[2] = 0;
        atomic_store(&s_mode, mode);
        atomic_store(&s_color, lib.mounted ? 1 : 0);
        atomic_store(&s_lit, lit);
        if (memcmp(s_grb, s_last_grb, sizeof(s_grb)) != 0) {
            if (led_send(s_grb) == ESP_OK) memcpy(s_last_grb, s_grb, sizeof(s_grb));
        }
        vTaskDelay(pdMS_TO_TICKS(20));
    }
}

esp_err_t status_led_init(void)
{
    esp_err_t err = led_hw_init();
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "WS2812 init failed: %s", esp_err_to_name(err));
        return err;
    }
    err = xTaskCreatePinnedToCore(status_led_task, "status_led", APP_STATUS_LED_TASK_STACK, NULL, APP_STATUS_LED_TASK_PRIO, &s_task, 0) == pdPASS ? ESP_OK : ESP_ERR_NO_MEM;
    if (err == ESP_OK) atomic_store(&s_initialized, true);
    return err;
}

void status_led_get_status(status_led_status_t *out)
{
    if (out == NULL) return;
    memset(out, 0, sizeof(*out));
    out->initialized = atomic_load(&s_initialized);
    int color = atomic_load(&s_color);
    int mode = atomic_load(&s_mode);
    out->sd_mounted = color == 1;
    out->bt_connected = mode != 2;
    out->playing = mode == 0;
    out->lit = atomic_load(&s_lit);
    snprintf(out->color, sizeof(out->color), "%s", color == 1 ? "green" : "red");
    snprintf(out->pattern, sizeof(out->pattern), "%s", mode == 2 ? "fast" : (mode == 1 ? "slow" : "solid"));
    out->tx_errors = atomic_load(&s_tx_errors);
}
