#include "usb_drive.h"
#include <stdatomic.h>
#include <stdlib.h>
#include "driver/sdmmc_host.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "sdmmc_cmd.h"
#include "tinyusb.h"
#include "tinyusb_default_config.h"
#include "tinyusb_msc.h"
#include "tusb.h"

static const char *TAG = "usb_drive";

static atomic_bool s_active;
static sdmmc_card_t *s_card;
static tinyusb_msc_storage_handle_t s_storage;
static bool s_msc_driver_installed;
static bool s_usb_driver_installed;
static bool s_sd_host_initialized;

/* Raw SDMMC card init only: no VFS mount, no FatFs registration and no diskio
 * driver. The card stays private to this module and is never accessible to the
 * device application in drive mode. */
static esp_err_t sd_raw_init(uint32_t khz, sdmmc_card_t **out_card)
{
    sdmmc_card_t *card = calloc(1, sizeof(*card));
    if (card == NULL) return ESP_ERR_NO_MEM;

    sdmmc_host_t host = SDMMC_HOST_DEFAULT();
    host.max_freq_khz = khz;
    sdmmc_slot_config_t slot = SDMMC_SLOT_CONFIG_DEFAULT();
    slot.width = APP_SD_BUS_WIDTH;
    slot.flags |= SDMMC_SLOT_FLAG_INTERNAL_PULLUP;

    esp_err_t err = (*host.init)();
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "SDMMC host init failed at %lu kHz: %s", (unsigned long)khz, esp_err_to_name(err));
        free(card);
        return err;
    }
    err = sdmmc_host_init_slot(host.slot, &slot);
    if (err == ESP_OK) {
        err = sdmmc_card_init(&host, card);
        if (err != ESP_OK) {
            ESP_LOGE(TAG, "SD card init failed at %lu kHz: %s", (unsigned long)khz, esp_err_to_name(err));
        }
    } else {
        ESP_LOGE(TAG, "SDMMC slot init failed: %s", esp_err_to_name(err));
    }
    if (err != ESP_OK) {
        (void)sdmmc_host_deinit();
        free(card);
        return err;
    }
    *out_card = card;
    return ESP_OK;
}

static esp_err_t sd_open(void)
{
    esp_err_t err = sd_raw_init(APP_SD_FREQ_HS_KHZ, &s_card);
    if (err == ESP_OK) {
        s_sd_host_initialized = true;
        return ESP_OK;
    }
    ESP_LOGW(TAG, "USB drive: retry microSD init at %lu kHz", (unsigned long)APP_SD_FREQ_FALLBACK_KHZ);
    err = sd_raw_init(APP_SD_FREQ_FALLBACK_KHZ, &s_card);
    if (err == ESP_OK) s_sd_host_initialized = true;
    return err;
}

/* Undo every resource acquired by usb_drive_try_boot() in reverse ownership order.
 * The caller must never start normal-mode services when this returns an error. */
static esp_err_t usb_drive_teardown(void)
{
    if (s_storage != NULL) {
        esp_err_t err = tinyusb_msc_delete_storage(s_storage);
        s_storage = NULL;
        if (err != ESP_OK) {
            ESP_LOGE(TAG, "MSC storage delete failed: %s", esp_err_to_name(err));
            return err;
        }
    }
    if (s_msc_driver_installed) {
        esp_err_t err = tinyusb_msc_uninstall_driver();
        if (err != ESP_OK) {
            ESP_LOGE(TAG, "MSC driver uninstall failed: %s", esp_err_to_name(err));
            return err;
        }
        s_msc_driver_installed = false;
    }
    if (s_usb_driver_installed) {
        esp_err_t err = tinyusb_driver_uninstall();
        if (err != ESP_OK) {
            ESP_LOGE(TAG, "TinyUSB driver uninstall failed: %s", esp_err_to_name(err));
            return err;
        }
        s_usb_driver_installed = false;
    }
    if (s_sd_host_initialized) {
        esp_err_t err = sdmmc_host_deinit();
        if (err != ESP_OK) {
            ESP_LOGE(TAG, "SDMMC host deinit failed: %s", esp_err_to_name(err));
            return err;
        }
        s_sd_host_initialized = false;
    }
    if (s_card != NULL) {
        free(s_card);
        s_card = NULL;
    }
    return ESP_OK;
}

static esp_err_t msc_start(sdmmc_card_t *card)
{
    /* No VBUS-monitor GPIO exists on this board and the module is bus-powered by
     * whichever USB port is plugged in, so keep VBUS monitoring disabled. */
    tinyusb_msc_driver_config_t msc_cfg = {0};
    /* Never let the device mount FatFs when the host ejects the LUN or the cable
     * is unplugged. Drive mode keeps the card owned by the USB host. */
    msc_cfg.user_flags.auto_mount_off = 1;
    msc_cfg.async_io_task = TINYUSB_TASK_CUSTOM(APP_USB_MSC_WORKER_STACK, APP_USB_MSC_WORKER_PRIO, tskNO_AFFINITY);
    esp_err_t err = tinyusb_msc_install_driver(&msc_cfg);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "MSC driver install failed: %s", esp_err_to_name(err));
        return err;
    }
    s_msc_driver_installed = true;

    tinyusb_msc_storage_config_t storage_cfg = {0};
    storage_cfg.medium.card = card;
    storage_cfg.mount_point = TINYUSB_MSC_STORAGE_MOUNT_USB;
    storage_cfg.fat_fs.base_path = NULL;
    storage_cfg.fat_fs.config.max_files = 1;
    storage_cfg.fat_fs.do_not_format = true;
    err = tinyusb_msc_new_storage_sdmmc(&storage_cfg, &s_storage);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "MSC storage create failed: %s", esp_err_to_name(err));
        s_storage = NULL;
        return err;
    }

    tinyusb_config_t usb_cfg = TINYUSB_DEFAULT_CONFIG();
    /* esp_tinyusb validates xCoreID <= SOC_CPU_CORES_NUM for the device task, so
     * use the default core affinity (tskNO_AFFINITY is only valid for the MSC
     * async worker below, which passes xCoreID straight to xTaskCreatePinnedToCore). */
    usb_cfg.task = TINYUSB_TASK_CUSTOM(APP_USB_MSC_TASK_STACK, APP_USB_MSC_TASK_PRIO, TINYUSB_DEFAULT_TASK_AFFINITY);
    err = tinyusb_driver_install(&usb_cfg);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "TinyUSB install failed: %s", esp_err_to_name(err));
        return err;
    }
    s_usb_driver_installed = true;
    return ESP_OK;
}

esp_err_t usb_drive_try_boot(void)
{
    if (s_active) return ESP_OK;

    esp_err_t err = sd_open();
    if (err != ESP_OK) {
        /* No card means there is nothing to expose over USB and no host I/O
         * can occur. Keep the original behaviour: normal mode starts without
         * a card and its hot-plug monitor mounts one when inserted. To get the
         * U-disk with a late card, reset/power-cycle with the card inserted. */
        ESP_LOGW(TAG, "microSD not ready for USB drive (%s); continuing normal boot", esp_err_to_name(err));
        return ESP_OK;
    }

    err = msc_start(s_card);
    if (err != ESP_OK) {
        esp_err_t td = usb_drive_teardown();
        if (td != ESP_OK) {
            ESP_LOGE(TAG, "USB drive start failed (%s) and teardown incomplete (%s); normal mode stays disabled",
                     esp_err_to_name(err), esp_err_to_name(td));
            return td;
        }
        /* USB never enumerated, so no host touched the card. Keep the device
         * usable as a normal player when the USB drive cannot be started. */
        ESP_LOGW(TAG, "USB drive start failed (%s); continuing normal boot", esp_err_to_name(err));
        return ESP_OK;
    }

    const uint64_t sectors = (uint64_t)s_card->csd.capacity;
    const uint32_t sector_size = (uint32_t)s_card->csd.sector_size;
    ESP_LOGI(TAG, "USB OTG drive probing host enumeration for %u ms (%llu x %lu byte sectors)",
             (unsigned)APP_USB_DRIVE_PROBE_MS, (unsigned long long)sectors, (unsigned long)sector_size);

    const int64_t start_us = esp_timer_get_time();
    const int64_t window_us = (int64_t)APP_USB_DRIVE_PROBE_MS * 1000;
    bool enumerated = false;
    while (esp_timer_get_time() - start_us < window_us) {
        if (tud_mounted()) {
            enumerated = true;
            break;
        }
        vTaskDelay(pdMS_TO_TICKS(10));
    }

    if (enumerated) {
        atomic_store(&s_active, true);
        ESP_LOGI(TAG, "USB OTG drive mode active: microSD is owned exclusively by the USB host");
        return ESP_OK;
    }

    ESP_LOGI(TAG, "No USB host enumerated within %u ms; releasing USB OTG and microSD for normal mode",
             (unsigned)APP_USB_DRIVE_PROBE_MS);
    err = usb_drive_teardown();
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "USB drive probe teardown incomplete (%s); refusing to start normal mode", esp_err_to_name(err));
        return err;
    }
    return ESP_OK;
}

bool usb_drive_is_active(void)
{
    return atomic_load(&s_active);
}
