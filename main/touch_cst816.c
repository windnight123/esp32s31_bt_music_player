#include "touch_cst816.h"
#include <string.h>
#include "board_config.h"
#include "driver/gpio.h"
#include "driver/i2c_master.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

static const char *TAG = "touch_cst816";

#define CST816_I2C_ADDR         0x15
#define CST816_REG_GESTURE      0x01
#define CST816_REG_DATA         0x02
#define CST816_REG_CHIP_ID      0xA7
#define CST816_REG_DIS_AUTOSLEEP 0xFE
#define CST816_RESET_MS         200

static i2c_master_bus_handle_t s_bus;
static i2c_master_dev_handle_t s_dev;
static bool s_ready;        /* I2C bus + device handle are usable */
static bool s_probed;       /* controller has ACKed at least once */
static uint8_t s_chip_id;   /* 0 until the controller ACKs and reports an id */
#if APP_TOUCH_INT_GPIO >= 0
static volatile bool s_irq_pending;
static touch_point_t s_cached;
static bool s_have_cached;
static int64_t s_last_irq_read_ms;

static volatile uint32_t s_irq_count;
static void IRAM_ATTR touch_cst816_int_isr(void *arg)
{
    (void)arg;
    s_irq_pending = true;
    s_irq_count++;
}
uint32_t touch_cst816_irq_count(void) { return s_irq_count; }
#endif

static esp_err_t cst_read_reg(uint8_t reg, uint8_t *data, size_t len)
{
    return i2c_master_transmit_receive(s_dev, &reg, 1, data, len, 50);
}

static esp_err_t cst_write_reg(uint8_t reg, uint8_t value)
{
    uint8_t buf[2] = {reg, value};
    return i2c_master_transmit(s_dev, buf, sizeof(buf), 50);
}

static void cst_hw_reset(void)
{
#if APP_TOUCH_RST_GPIO >= 0
    gpio_set_level((gpio_num_t)APP_TOUCH_RST_GPIO, 0);
    vTaskDelay(pdMS_TO_TICKS(CST816_RESET_MS));
    gpio_set_level((gpio_num_t)APP_TOUCH_RST_GPIO, 1);
    vTaskDelay(pdMS_TO_TICKS(CST816_RESET_MS));
#endif
}

/* One-time best-effort identification. CST816 variants (CST816T/S/D) may
 * NACK while idle or asleep and only answer I2C after an IRQ event, so a
 * missing ACK at boot is NOT treated as a fatal error: the polling read path
 * keeps trying and latches the id as soon as the controller answers. */
static bool cst_try_identify(void)
{
    if (i2c_master_probe(s_bus, CST816_I2C_ADDR, 50) != ESP_OK) return false;
    uint8_t id = 0;
    if (cst_read_reg(CST816_REG_CHIP_ID, &id, 1) != ESP_OK) return false;
    s_chip_id = id;
    s_probed = true;
    /* CST816T/S auto-sleeps after idle; writing a non-zero value to 0xFE
     * disables auto sleep so the next poll keeps answering. Best effort. */
    (void)cst_write_reg(CST816_REG_DIS_AUTOSLEEP, 0xFF);
    ESP_LOGI(TAG, "CST816 ready, chip id 0x%02X", id);
    return true;
}

esp_err_t touch_cst816_init(void)
{
    esp_err_t err = ESP_OK;
#if APP_TOUCH_RST_GPIO >= 0
    gpio_config_t rst_cfg = {
        .pin_bit_mask = 1ULL << APP_TOUCH_RST_GPIO,
        .mode = GPIO_MODE_OUTPUT,
        .pull_up_en = GPIO_PULLUP_DISABLE,
        .pull_down_en = GPIO_PULLDOWN_DISABLE,
        .intr_type = GPIO_INTR_DISABLE,
    };
    err = gpio_config(&rst_cfg);
    if (err != ESP_OK) return err;
    gpio_set_level((gpio_num_t)APP_TOUCH_RST_GPIO, 1);
#endif
#if APP_TOUCH_INT_GPIO >= 0
    gpio_config_t int_cfg = {
        .pin_bit_mask = 1ULL << APP_TOUCH_INT_GPIO,
        .mode = GPIO_MODE_INPUT,
        .pull_up_en = GPIO_PULLUP_ENABLE,
        .pull_down_en = GPIO_PULLDOWN_DISABLE,
        .intr_type = GPIO_INTR_ANYEDGE,
    };
    err = gpio_config(&int_cfg);
    if (err != ESP_OK) return err;
    /* Install the shared GPIO ISR service once; ignore if already installed. */
    esp_err_t isr_err = gpio_install_isr_service(0);
    if (isr_err != ESP_OK && isr_err != ESP_ERR_INVALID_STATE) {
        ESP_LOGW(TAG, "gpio_install_isr_service failed: %s", esp_err_to_name(isr_err));
    }
    err = gpio_isr_handler_add((gpio_num_t)APP_TOUCH_INT_GPIO, touch_cst816_int_isr, NULL);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "gpio_isr_handler_add(IO%d) failed: %s", APP_TOUCH_INT_GPIO, esp_err_to_name(err));
        return err;
    }
    ESP_LOGI(TAG, "touch IRQ enabled on IO%d (any edge)", APP_TOUCH_INT_GPIO);
#endif
    i2c_master_bus_config_t bus_cfg = {
        .i2c_port = (i2c_port_num_t)APP_TOUCH_I2C_PORT,
        .sda_io_num = APP_TOUCH_SDA_GPIO,
        .scl_io_num = APP_TOUCH_SCL_GPIO,
        .clk_source = I2C_CLK_SRC_DEFAULT,
        .glitch_ignore_cnt = 7,
        .intr_priority = 0,
        .trans_queue_depth = 0,
        .flags.enable_internal_pullup = true,
    };
    err = i2c_new_master_bus(&bus_cfg, &s_bus);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "i2c_new_master_bus failed: %s", esp_err_to_name(err));
        s_bus = NULL;
        return err;
    }
    i2c_device_config_t dev_cfg = {
        .dev_addr_length = I2C_ADDR_BIT_LEN_7,
        .device_address = CST816_I2C_ADDR,
        .scl_speed_hz = APP_TOUCH_I2C_HZ,
    };
    err = i2c_master_bus_add_device(s_bus, &dev_cfg, &s_dev);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "add device failed: %s", esp_err_to_name(err));
        s_dev = NULL;
        return err;
    }
    s_ready = true;
    cst_hw_reset();
    if (!cst_try_identify()) {
        ESP_LOGW(TAG, "CST816 not answering yet at 0x%02X (SDA=IO%d SCL=IO%d); will keep polling, check module power/wiring",
                 CST816_I2C_ADDR, APP_TOUCH_SDA_GPIO, APP_TOUCH_SCL_GPIO);
        /* Bus is up; touch becomes available automatically once the controller
         * ACKs. Report OK so the UI still initializes with touch enabled. */
    }
    return ESP_OK;
}

bool touch_cst816_ready(void) { return s_ready; }

bool touch_cst816_probed(void) { return s_probed; }

uint8_t touch_cst816_chip_id(void) { return s_chip_id; }

bool touch_cst816_read(touch_point_t *out)
{
    if (!s_ready || out == NULL) return false;
    memset(out, 0, sizeof(*out));
#if APP_TOUCH_INT_GPIO >= 0
    /* Interrupt-driven: TP_INT is active-low and pulses on touch/release.
     * The CST816 latches coordinates in its buffer on each event, so we only
     * touch I2C when the IRQ flag is set. While a finger is down the IRQ line
     * stays asserted (level low) on most CST816 variants, so also re-poll at
     * a modest 20 ms cadence while INT is low. */
    bool irq = s_irq_pending;
    s_irq_pending = false;
    int64_t now_ms = esp_timer_get_time() / 1000;
    bool int_low = gpio_get_level((gpio_num_t)APP_TOUCH_INT_GPIO) == 0;
    if (!irq && int_low && (now_ms - s_last_irq_read_ms) >= 20) {
        irq = true; /* keep tracking while finger stays down */
    }
    if (!irq) {
        /* No new event: report the cached pressed state until release IRQ. */
        if (s_have_cached) { *out = s_cached; return s_cached.pressed; }
        return false;
    }
    s_last_irq_read_ms = now_ms;
#endif
    uint8_t raw[5] = {0};
    if (cst_read_reg(CST816_REG_DATA, raw, sizeof(raw)) != ESP_OK) {
        return false;
    }
    if (!s_probed) {
        /* First successful data transfer since boot: latch identity with a
         * plain register read (no nested probe/write transactions here). */
        uint8_t id = 0;
        if (cst_read_reg(CST816_REG_CHIP_ID, &id, 1) == ESP_OK) {
            s_chip_id = id;
            s_probed = true;
            ESP_LOGI(TAG, "CST816 answered after boot, chip id 0x%02X", id);
            (void)cst_write_reg(CST816_REG_DIS_AUTOSLEEP, 0xFF);
        }
    }
#if APP_TOUCH_INT_GPIO >= 0
    bool pressed = touch_cst816_parse(raw, out);
    if (pressed == false) { s_have_cached = false; s_cached = *out; return false; }
    s_cached = *out;
    s_have_cached = true;
    return true;
#else
    return touch_cst816_parse(raw, out);
#endif
}
