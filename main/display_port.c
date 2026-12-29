#include "display_port.h"
#include <string.h>
#include "board_config.h"
#include "driver/gpio.h"
#include "driver/spi_master.h"
#include "esp_heap_caps.h"
#include "esp_lcd_panel_io.h"
#include "esp_lcd_panel_commands.h"
#include "esp_lcd_panel_ops.h"
#include "esp_lcd_panel_st7789.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "touch_cst816.h"
#include "ui_logic.h"

static const char *TAG = "display_port";

static SemaphoreHandle_t s_lvgl_lock;
static esp_lcd_panel_io_handle_t s_io;
static esp_lcd_panel_handle_t s_panel;
static lv_display_t *s_disp;
static lv_indev_t *s_indev;
static volatile bool s_initialized;
static volatile bool s_backlight_on;
static volatile uint32_t s_flush_count;
static volatile uint32_t s_flush_errors;
static volatile uint32_t s_lv_timer_max_ms;
static volatile uint32_t s_timer_calls;
static volatile uint32_t s_flush_done_calls;

/* LVGL draw buffers live in internal DMA-capable RAM. After the audio,
 * Bluetooth and TinyUSB stacks have initialized, internal DRAM headroom is
 * only ~50 KB on this board, so the buffers must stay small. A single
 * 20-line buffer (320 * 20 * 2 = 12.8 KB) is enough for partial rendering;
 * frames are pushed to the panel in 20-line strips. */
#define DISP_BUF_LINES 10
#define DISP_BUF_BYTES (APP_LCD_H_RES * DISP_BUF_LINES * 2)

static void disp_backlight(bool on)
{
#if APP_LCD_BL_GPIO >= 0
    gpio_set_level((gpio_num_t)APP_LCD_BL_GPIO, on ? APP_LCD_BL_ON_LEVEL : !APP_LCD_BL_ON_LEVEL);
#endif
    s_backlight_on = on;
}

static uint32_t lvgl_tick_get_cb(void)
{
    return (uint32_t)(esp_timer_get_time() / 1000LL);
}

/* Called from the SPI ISR context when the last color chunk has been sent. */
static bool disp_flush_done_cb(esp_lcd_panel_io_handle_t panel_io, esp_lcd_panel_io_event_data_t *edata, void *user_ctx)
{
    (void)panel_io;
    (void)edata;
    s_flush_done_calls++;
    lv_display_t *disp = (lv_display_t *)user_ctx;
    lv_display_flush_ready(disp);
    return false;
}

static void disp_flush_cb(lv_display_t *disp, const lv_area_t *area, uint8_t *px_map)
{
    esp_lcd_panel_handle_t panel = (esp_lcd_panel_handle_t)lv_display_get_user_data(disp);
    if (panel == NULL) {
        lv_display_flush_ready(disp);
        return;
    }
    int32_t w = area->x2 - area->x1 + 1;
    int32_t h = area->y2 - area->y1 + 1;
    /* ST7789 expects big-endian RGB565; LVGL renders little-endian on this
     * RISC-V target, so swap bytes in place before handing off to DMA. */
    lv_draw_sw_rgb565_swap(px_map, (uint32_t)w * (uint32_t)h);
    esp_err_t err = esp_lcd_panel_draw_bitmap(panel, area->x1, area->y1, area->x2 + 1, area->y2 + 1, px_map);
    if (err != ESP_OK) {
        s_flush_errors++;
        ESP_LOGE(TAG, "draw_bitmap failed: %s", esp_err_to_name(err));
        lv_display_flush_ready(disp);
    } else {
        s_flush_count++;
    }
}

static void touch_read_cb(lv_indev_t *indev, lv_indev_data_t *data)
{
    (void)indev;
    touch_point_t tp;
    if (touch_cst816_read(&tp) && tp.pressed) {
        uint16_t rx = 0, ry = 0;
        ui_touch_map(tp.x, tp.y, APP_LCD_NATIVE_W, APP_LCD_NATIVE_H,
                     APP_LCD_SWAP_XY, APP_LCD_MIRROR_X, APP_LCD_MIRROR_Y,
                     APP_LCD_H_RES, APP_LCD_V_RES, &rx, &ry);
        data->point.x = (int32_t)rx;
        data->point.y = (int32_t)ry;
        data->state = LV_INDEV_STATE_PRESSED;
    } else {
        data->state = LV_INDEV_STATE_RELEASED;
    }
}

/* Full ST7789 init sequence ported verbatim from the user's verified driver
 * f401re_cubemx_v3/Src/TFT_ST7789.c:tft_st7789_seq() (v2.0.1, SPI mode 3).
 * IDF's minimal esp_lcd_panel_st7789 omits the power/gamma registers, which
 * leaves this panel black even though the backlight is on. */
static esp_err_t st7789_full_init(esp_lcd_panel_io_handle_t io)
{
    esp_err_t err;
    /* Robust hardware reset: reflashing resets the MCU while the panel stays
     * powered; a panel left in RAMWR-wait would swallow the first commands. */
    if (APP_LCD_RST_GPIO >= 0) {
        gpio_set_level((gpio_num_t)APP_LCD_RST_GPIO, 0);
        vTaskDelay(pdMS_TO_TICKS(50));
        gpio_set_level((gpio_num_t)APP_LCD_RST_GPIO, 1);
        vTaskDelay(pdMS_TO_TICKS(200));
    }
    err = esp_lcd_panel_io_tx_param(io, LCD_CMD_SWRESET, NULL, 0);
    if (err != ESP_OK) return err;
    vTaskDelay(pdMS_TO_TICKS(150));

    /* MADCTL: portrait, top-left origin; RGB or BGR order. */
    uint8_t madctl = (APP_LCD_RGB_ORDER == 0) ? 0x00 : 0x08;
    err = esp_lcd_panel_io_tx_param(io, LCD_CMD_MADCTL, &madctl, 1);
    if (err != ESP_OK) return err;
    uint8_t colmod = 0x55; /* 16-bit RGB565 */
    err = esp_lcd_panel_io_tx_param(io, LCD_CMD_COLMOD, &colmod, 1);
    if (err != ESP_OK) return err;

    static const uint8_t porctrl[] = {0x0C, 0x0C, 0x00, 0x33, 0x33};
    static const uint8_t gctrl[]   = {0x35};
    static const uint8_t vcoms[]   = {0x19};
    static const uint8_t lcmctrl[] = {0x2C};
    static const uint8_t vdvvrhen[]= {0x01};
    static const uint8_t vrhs[]    = {0x12};
    static const uint8_t vdvs[]    = {0x20};
    static const uint8_t frctrl2[] = {0x0F};
    static const uint8_t pwctrl1[] = {0xA4, 0xA1};
    static const uint8_t pvgamma[] = {0xD0,0x00,0x05,0x0E,0x15,0x0D,0x37,0x43,
                                      0x47,0x09,0x15,0x12,0x16,0x19};
    static const uint8_t nvgamma[] = {0xD0,0x00,0x05,0x0D,0x0C,0x06,0x2D,0x44,
                                      0x40,0x0E,0x1C,0x18,0x16,0x19};
    struct { int cmd; const uint8_t *data; size_t len; } tbl[] = {
        {0xB2, porctrl, sizeof(porctrl)},
        {0xB7, gctrl,   sizeof(gctrl)},
        {0xBB, vcoms,   sizeof(vcoms)},
        {0xC0, lcmctrl, sizeof(lcmctrl)},
        {0xC2, vdvvrhen,sizeof(vdvvrhen)},
        {0xC3, vrhs,    sizeof(vrhs)},
        {0xC4, vdvs,    sizeof(vdvs)},
        {0xC6, frctrl2, sizeof(frctrl2)},
        {0xD0, pwctrl1, sizeof(pwctrl1)},
        {0xE0, pvgamma, sizeof(pvgamma)},
        {0xE1, nvgamma, sizeof(nvgamma)},
    };
    for (size_t i = 0; i < sizeof(tbl) / sizeof(tbl[0]); i++) {
        err = esp_lcd_panel_io_tx_param(io, tbl[i].cmd, tbl[i].data, tbl[i].len);
        if (err != ESP_OK) return err;
    }
    /* INVOFF: this panel needs no inversion (verified in f401re_cubemx_v3). */
    err = esp_lcd_panel_io_tx_param(io, LCD_CMD_INVOFF, NULL, 0);
    if (err != ESP_OK) return err;
    err = esp_lcd_panel_io_tx_param(io, LCD_CMD_SLPOUT, NULL, 0);
    if (err != ESP_OK) return err;
    vTaskDelay(pdMS_TO_TICKS(250));
    err = esp_lcd_panel_io_tx_param(io, LCD_CMD_DISPON, NULL, 0);
    if (err != ESP_OK) return err;
    vTaskDelay(pdMS_TO_TICKS(150));
    return ESP_OK;
}

static int s_spi_mode = APP_LCD_SPI_MODE;
static uint32_t s_pclk_hz = APP_LCD_PCLK_HZ;

static esp_err_t lcd_hw_init(void)
{
    esp_err_t err = ESP_OK;
#if APP_LCD_BL_GPIO >= 0
    gpio_config_t bl_cfg = {
        .pin_bit_mask = 1ULL << APP_LCD_BL_GPIO,
        .mode = GPIO_MODE_OUTPUT,
        .pull_up_en = GPIO_PULLUP_DISABLE,
        .pull_down_en = GPIO_PULLDOWN_DISABLE,
        .intr_type = GPIO_INTR_DISABLE,
    };
    err = gpio_config(&bl_cfg);
    if (err != ESP_OK) return err;
    disp_backlight(false);
#endif
    spi_bus_config_t bus_cfg = {
        .sclk_io_num = APP_LCD_SCLK_GPIO,
        .mosi_io_num = APP_LCD_MOSI_GPIO,
        .miso_io_num = -1,
        .quadwp_io_num = -1,
        .quadhd_io_num = -1,
        .max_transfer_sz = DISP_BUF_BYTES,
    };
    err = spi_bus_initialize((spi_host_device_t)APP_LCD_SPI_HOST, &bus_cfg, SPI_DMA_CH_AUTO);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "spi_bus_initialize failed: %s", esp_err_to_name(err));
        return err;
    }
    esp_lcd_panel_io_spi_config_t io_cfg = {
        .cs_gpio_num = APP_LCD_CS_GPIO,
        .dc_gpio_num = APP_LCD_DC_GPIO,
        .spi_mode = s_spi_mode,
        .pclk_hz = s_pclk_hz,
        .trans_queue_depth = 4,
        .on_color_trans_done = NULL,
        .user_ctx = NULL,
        .lcd_cmd_bits = 8,
        .lcd_param_bits = 8,
        .cs_ena_pretrans = 0,
        .cs_ena_posttrans = 0,
    };
    err = esp_lcd_new_panel_io_spi((esp_lcd_spi_bus_handle_t)APP_LCD_SPI_HOST, &io_cfg, &s_io);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "esp_lcd_new_panel_io_spi failed: %s", esp_err_to_name(err));
        return err;
    }
    esp_lcd_panel_dev_config_t panel_cfg = {
        .reset_gpio_num = APP_LCD_RST_GPIO,
        .rgb_ele_order = (APP_LCD_RGB_ORDER == 0) ? LCD_RGB_ELEMENT_ORDER_RGB : LCD_RGB_ELEMENT_ORDER_BGR,
        .bits_per_pixel = 16,
    };
    err = esp_lcd_new_panel_st7789(s_io, &panel_cfg, &s_panel);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "esp_lcd_new_panel_st7789 failed: %s", esp_err_to_name(err));
        return err;
    }
    /* Robust reset from f401re_cubemx_v3 过程记录 §9.4: a panel left powered
     * during MCU reflash can sit in RAMWR-wait and swallow all init commands. */
    if (APP_LCD_RST_GPIO >= 0) {
        gpio_set_level((gpio_num_t)APP_LCD_RST_GPIO, 0);
        vTaskDelay(pdMS_TO_TICKS(50));
        gpio_set_level((gpio_num_t)APP_LCD_RST_GPIO, 1);
        vTaskDelay(pdMS_TO_TICKS(200));
    }
    err = esp_lcd_panel_io_tx_param(s_io, LCD_CMD_SWRESET, NULL, 0);
    if (err != ESP_OK) return err;
    vTaskDelay(pdMS_TO_TICKS(150));
    err = esp_lcd_panel_init(s_panel);
    if (err != ESP_OK) return err;
    err = esp_lcd_panel_set_gap(s_panel, APP_LCD_X_GAP, APP_LCD_Y_GAP);
    if (err != ESP_OK) return err;
    err = esp_lcd_panel_swap_xy(s_panel, APP_LCD_SWAP_XY);
    if (err != ESP_OK) return err;
    err = esp_lcd_panel_mirror(s_panel, APP_LCD_MIRROR_X, APP_LCD_MIRROR_Y);
    if (err != ESP_OK) return err;
    err = esp_lcd_panel_invert_color(s_panel, APP_LCD_INVERT_COLOR);
    if (err != ESP_OK) return err;
    err = esp_lcd_panel_disp_on_off(s_panel, true);
    if (err != ESP_OK) return err;
    return ESP_OK;
}

static esp_err_t lvgl_init(void)
{
    s_lvgl_lock = xSemaphoreCreateRecursiveMutex();
    if (s_lvgl_lock == NULL) return ESP_ERR_NO_MEM;
    lv_init();
    lv_tick_set_cb(lvgl_tick_get_cb);
    s_disp = lv_display_create(APP_LCD_H_RES, APP_LCD_V_RES);
    if (s_disp == NULL) return ESP_ERR_NO_MEM;
    lv_display_set_color_format(s_disp, LV_COLOR_FORMAT_RGB565);
    void *buf1 = spi_bus_dma_memory_alloc((spi_host_device_t)APP_LCD_SPI_HOST, DISP_BUF_BYTES, 0);
    if (buf1 == NULL) {
        ESP_LOGE(TAG, "LVGL DMA draw buffer allocation failed (%u bytes)", (unsigned)DISP_BUF_BYTES);
        return ESP_ERR_NO_MEM;
    }
    /* Single buffer: LVGL waits for the flush-ready callback before reusing it. */
    lv_display_set_buffers(s_disp, buf1, NULL, DISP_BUF_BYTES, LV_DISPLAY_RENDER_MODE_PARTIAL);
    lv_display_set_user_data(s_disp, s_panel);
    lv_display_set_flush_cb(s_disp, disp_flush_cb);
    const esp_lcd_panel_io_callbacks_t cbs = {
        .on_color_trans_done = disp_flush_done_cb,
    };
    esp_err_t err = esp_lcd_panel_io_register_event_callbacks(s_io, &cbs, s_disp);
    if (err != ESP_OK) return err;

    s_indev = lv_indev_create();
    if (s_indev == NULL) return ESP_ERR_NO_MEM;
    lv_indev_set_type(s_indev, LV_INDEV_TYPE_POINTER);
    lv_indev_set_read_cb(s_indev, touch_read_cb);
    lv_indev_set_display(s_indev, s_disp);
    /* Tick source is lv_tick_set_cb(lvgl_tick_get_cb) reading esp_timer_get_time,
     * so no periodic tick timer is needed. */
    return ESP_OK;
}

static void lvgl_task(void *arg)
{
    (void)arg;
    for (;;) {
        uint32_t wait_ms;
        int64_t t0 = esp_timer_get_time();
        s_timer_calls++;
        if (xSemaphoreTakeRecursive(s_lvgl_lock, portMAX_DELAY) == pdTRUE) {
            wait_ms = lv_timer_handler();
            xSemaphoreGiveRecursive(s_lvgl_lock);
        } else {
            wait_ms = 10;
        }
        uint32_t elapsed_ms = (uint32_t)((esp_timer_get_time() - t0) / 1000);
        if (elapsed_ms > s_lv_timer_max_ms) s_lv_timer_max_ms = elapsed_ms;
        if (wait_ms < 2) wait_ms = 2;
        if (wait_ms > 20) wait_ms = 20;
        vTaskDelay(pdMS_TO_TICKS(wait_ms));
    }
}

bool display_port_lock(uint32_t timeout_ms)
{
    if (s_lvgl_lock == NULL) return false;
    return xSemaphoreTakeRecursive(s_lvgl_lock, pdMS_TO_TICKS(timeout_ms)) == pdTRUE;
}

void display_port_unlock(void)
{
    if (s_lvgl_lock != NULL) xSemaphoreGiveRecursive(s_lvgl_lock);
}

esp_err_t display_port_init(void)
{
    if (s_initialized) return ESP_OK;
    esp_err_t err = lcd_hw_init();
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "LCD init failed: %s", esp_err_to_name(err));
        return err;
    }
    err = lvgl_init();
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "LVGL init failed: %s", esp_err_to_name(err));
        return err;
    }
#if APP_LCD_LVGL_ENABLED
    /* Pin LVGL to core 0 so its 200 ms refresh/scroll animations never preempt
     * the core-1 A2DP encoder during playback. */
    BaseType_t ok = xTaskCreatePinnedToCore(lvgl_task, "lvgl", APP_LVGL_TASK_STACK, NULL, APP_LVGL_TASK_PRIO, NULL, 0);
    if (ok != pdPASS) return ESP_ERR_NO_MEM;
#endif
    s_initialized = true;
    ESP_LOGI(TAG, "ST7789 %dx%d ready (SPI%d @ %u Hz, %d-line single buffer)", APP_LCD_H_RES, APP_LCD_V_RES,
             (int)APP_LCD_SPI_HOST, (unsigned)APP_LCD_PCLK_HZ, DISP_BUF_LINES);
    return ESP_OK;
}

void display_port_backlight(bool on)
{
    disp_backlight(on);
}

esp_err_t display_port_set_spi_mode(int mode, uint32_t pclk_hz)
{
    if (mode < 0 || mode > 3) return ESP_ERR_INVALID_ARG;
    s_spi_mode = mode;
    s_pclk_hz = pclk_hz;
    /* Tear down only the panel and IO, keep the SPI bus (pins/DMA) intact. */
    if (s_panel != NULL) {
        esp_lcd_panel_del(s_panel);
        s_panel = NULL;
    }
    if (s_io != NULL) {
        esp_lcd_panel_io_del(s_io);
        s_io = NULL;
    }
    esp_lcd_panel_io_spi_config_t io_cfg = {
        .cs_gpio_num = APP_LCD_CS_GPIO,
        .dc_gpio_num = APP_LCD_DC_GPIO,
        .spi_mode = s_spi_mode,
        .pclk_hz = s_pclk_hz,
        .trans_queue_depth = 4,
        .on_color_trans_done = NULL,
        .user_ctx = NULL,
        .lcd_cmd_bits = 8,
        .lcd_param_bits = 8,
    };
    esp_err_t err = esp_lcd_new_panel_io_spi((esp_lcd_spi_bus_handle_t)APP_LCD_SPI_HOST, &io_cfg, &s_io);
    if (err != ESP_OK) return err;
    esp_lcd_panel_dev_config_t panel_cfg = {
        .reset_gpio_num = -1,
        .rgb_ele_order = (APP_LCD_RGB_ORDER == 0) ? LCD_RGB_ELEMENT_ORDER_RGB : LCD_RGB_ELEMENT_ORDER_BGR,
        .bits_per_pixel = 16,
    };
    err = esp_lcd_new_panel_st7789(s_io, &panel_cfg, &s_panel);
    if (err != ESP_OK) return err;
    /* Robust reset from f401re_cubemx_v3 过程记录 §9.4: a panel left powered
     * during MCU reflash can sit in RAMWR-wait and swallow all init commands. */
    if (APP_LCD_RST_GPIO >= 0) {
        gpio_set_level((gpio_num_t)APP_LCD_RST_GPIO, 0);
        vTaskDelay(pdMS_TO_TICKS(50));
        gpio_set_level((gpio_num_t)APP_LCD_RST_GPIO, 1);
        vTaskDelay(pdMS_TO_TICKS(200));
    }
    err = esp_lcd_panel_io_tx_param(s_io, LCD_CMD_SWRESET, NULL, 0);
    if (err != ESP_OK) return err;
    vTaskDelay(pdMS_TO_TICKS(150));
    err = esp_lcd_panel_init(s_panel);
    if (err != ESP_OK) return err;
    err = esp_lcd_panel_set_gap(s_panel, APP_LCD_X_GAP, APP_LCD_Y_GAP);
    if (err != ESP_OK) return err;
    err = esp_lcd_panel_swap_xy(s_panel, APP_LCD_SWAP_XY);
    if (err != ESP_OK) return err;
    err = esp_lcd_panel_mirror(s_panel, APP_LCD_MIRROR_X, APP_LCD_MIRROR_Y);
    return err;
}

esp_err_t display_port_fill_color(uint16_t rgb565)
{
    if (s_panel == NULL) return ESP_ERR_INVALID_STATE;
    /* Draw in 16-line strips using a static internal DMA-capable buffer. */
    const int lines = 16;
    const size_t bytes = (size_t)APP_LCD_H_RES * lines * 2;
    static uint16_t *s_fill_buf;
    if (s_fill_buf == NULL) {
        s_fill_buf = (uint16_t *)spi_bus_dma_memory_alloc((spi_host_device_t)APP_LCD_SPI_HOST, bytes, 0);
        if (s_fill_buf == NULL) return ESP_ERR_NO_MEM;
    }
    uint16_t be_color = (uint16_t)((rgb565 >> 8) | (rgb565 << 8)); /* ST7789 expects big-endian RGB565 */
    for (size_t i = 0; i < (size_t)APP_LCD_H_RES * lines; i++) s_fill_buf[i] = be_color;
    esp_err_t err = ESP_OK;
    for (int y = 0; y < APP_LCD_V_RES && err == ESP_OK; y += lines) {
        int h = (y + lines <= APP_LCD_V_RES) ? lines : (APP_LCD_V_RES - y);
        err = esp_lcd_panel_draw_bitmap(s_panel, 0, y, APP_LCD_H_RES, y + h, s_fill_buf);
        if (err != ESP_OK) {
            ESP_LOGE(TAG, "fill_color y=%d h=%d failed: %s", y, h, esp_err_to_name(err));
        }
    }
    if (err == ESP_OK) s_flush_count++;
    else s_flush_errors++;
    return err;
}

void display_port_get_status(display_port_status_t *out)
{
    if (out == NULL) return;
    memset(out, 0, sizeof(*out));
    out->initialized = s_initialized;
    out->touch_ready = touch_cst816_ready();
    out->touch_probed = touch_cst816_probed();
    out->touch_irq_count = touch_cst816_irq_count();
    out->backlight_on = s_backlight_on;
    out->touch_chip_id = touch_cst816_chip_id();
    out->flush_count = s_flush_count;
    out->flush_errors = s_flush_errors;
    out->lv_timer_max_ms = s_lv_timer_max_ms;
    out->timer_calls = s_timer_calls;
    out->flush_done_calls = s_flush_done_calls;
    out->pclk_hz = s_pclk_hz;
    out->spi_mode = s_spi_mode;
    out->bl_level = gpio_get_level((gpio_num_t)APP_LCD_BL_GPIO);
    out->sclk_level = gpio_get_level((gpio_num_t)APP_LCD_SCLK_GPIO);
    out->mosi_level = gpio_get_level((gpio_num_t)APP_LCD_MOSI_GPIO);
    out->cs_level = gpio_get_level((gpio_num_t)APP_LCD_CS_GPIO);
    out->dc_level = gpio_get_level((gpio_num_t)APP_LCD_DC_GPIO);
    out->rst_level = gpio_get_level((gpio_num_t)APP_LCD_RST_GPIO);
    snprintf(out->panel, sizeof(out->panel), "st7789");
    snprintf(out->touch, sizeof(out->touch), "%s", out->touch_ready ? "cst816" : "none");
}
