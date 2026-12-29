#include "key_button.h"
#include "audio_player.h"
#include "board_config.h"
#include "driver/gpio.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "key_logic.h"

static const char *TAG = "key_button";

static void key_button_task(void *arg)
{
    (void)arg;
    key_debounce_t debounce;
    key_debounce_init(&debounce);
    for (;;) {
        /* SW3 shorts IO43 to GND when pressed (external 5.1k pull-up + 100nF). */
        bool raw_pressed = gpio_get_level((gpio_num_t)APP_KEY_GPIO) == 0;
        uint32_t now_ms = (uint32_t)(esp_timer_get_time() / 1000);
        if (key_debounce_update(&debounce, raw_pressed, now_ms, APP_KEY_DEBOUNCE_MS)) {
            esp_err_t err = audio_player_toggle_play_pause();
            if (err != ESP_OK) {
                ESP_LOGW(TAG, "KEY toggle rejected: %s", esp_err_to_name(err));
            }
        }
        vTaskDelay(pdMS_TO_TICKS(APP_KEY_POLL_MS));
    }
}

esp_err_t key_button_init(void)
{
    gpio_config_t cfg = {
        .pin_bit_mask = 1ULL << APP_KEY_GPIO,
        .mode = GPIO_MODE_INPUT,
        .pull_up_en = GPIO_PULLUP_ENABLE,
        .pull_down_en = GPIO_PULLDOWN_DISABLE,
        .intr_type = GPIO_INTR_DISABLE,
    };
    esp_err_t err = gpio_config(&cfg);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "GPIO%d config failed: %s", APP_KEY_GPIO, esp_err_to_name(err));
        return err;
    }
    if (xTaskCreatePinnedToCore(key_button_task, "key_button", APP_KEY_TASK_STACK, NULL, APP_KEY_TASK_PRIO, NULL, 0) != pdPASS) {
        ESP_LOGE(TAG, "key task create failed");
        return ESP_ERR_NO_MEM;
    }
    return ESP_OK;
}
