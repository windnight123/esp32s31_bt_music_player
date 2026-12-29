#pragma once

/* Hardware and application constants for WeAct ESP32S31-A V1.0. */
#define APP_BOARD_NAME             "WeAct ESP32S31-A"
#define APP_FW_VERSION             "0.1.0"
#define APP_PROTOCOL_VERSION       1

#define APP_SD_MOUNT_POINT         "/sdcard"
#define APP_SD_BUS_WIDTH           4
#define APP_SD_FREQ_HS_KHZ         40000
#define APP_SD_FREQ_FALLBACK_KHZ   20000
#define APP_SD_MAX_FILES           8
#define APP_MAX_TRACKS             512
#define APP_TRACK_PATH_MAX         384

#define APP_PLAYBACK_HZ            44100U
#define APP_PLAYBACK_CHANNELS      2U
#define APP_PCM_RING_BYTES         (256U * 1024U)
/* 16 KiB stereo s16 @44.1 kHz = 93 ms of audio; FLAC refills 64 KiB in ~48 ms
 * (~7x realtime), so the old 64 KiB (371 ms) threshold only added latency. */
#define APP_PCM_PREBUFFER_BYTES    (16U * 1024U)
/* Paused for at most this long: keep the A2DP stream + encoder running and
 * feed silence so resume is immediate (no SUSPEND/START + sink re-buffer).
 * After the timeout the normal suspend path frees CPU/radio. 0 = suspend at
 * once (old behaviour). */
#define APP_PAUSE_KEEPALIVE_MS     30000U
#define APP_PCM_OUT_CAP_FRAMES     16384U
#define APP_CODEC_IN_MAX_FRAMES    2048U
#define APP_MP3_READ_BUF_BYTES     8192U
#define APP_WAV_SCRATCH_BYTES      (APP_CODEC_IN_MAX_FRAMES * 2U * 4U)

#define APP_DEFAULT_VOLUME         60
#define APP_MAX_SCAN_DEVICES       32
#define APP_USB_RX_BUFFER_BYTES    8192U
#define APP_USB_TX_BUFFER_BYTES    8192U
#define APP_CMD_LINE_MAX           4096U
#define APP_PLAYER_TASK_STACK      32768U
#define APP_PLAYER_TASK_PRIO       6
#define APP_SERIAL_TASK_STACK      12288U
#define APP_SERIAL_TASK_PRIO       5
/* Serial reader on core 1: core 1 is mostly idle (a2dp_tx prio 12) whereas
 * core 0 runs LVGL/touch (prio 3). Keeps status polling from starving touch. */
#define APP_SERIAL_TASK_CORE       1
#define APP_BT_TASK_STACK          8192U
#define APP_BT_TASK_PRIO           7
#define APP_A2DP_TX_TASK_STACK     12288U
#define APP_A2DP_TX_TASK_PRIO      12   /* highest audio prio: preempt anything on core 1 */

/* Boot mode arbitration: USB OTG (USB@HS) disk mode vs. music player.
 * The board has no OTG VBUS-detect GPIO (VBUS1 only feeds +5V through D1), so
 * the mode is decided by host enumeration during a short window after reset.
 * If the USB host enumerates the device in that window, USB drive mode owns
 * the microSD until the next reset/power cycle; otherwise normal playback
 * starts after the window. */
#define APP_USB_DRIVE_PROBE_MS       2000U
#define APP_USB_DRIVE_TASK_STACK     4096U
#define APP_USB_DRIVE_TASK_PRIO      5
#define APP_USB_MSC_TASK_STACK       4096U
#define APP_USB_MSC_TASK_PRIO        5
#define APP_USB_MSC_WORKER_STACK     4096U
#define APP_USB_MSC_WORKER_PRIO      5

/* Onboard User KEY (SW3): active-low, 5.1k pull-up + 100nF on IO43. */
#define APP_KEY_GPIO                 43
#define APP_KEY_DEBOUNCE_MS          30U
#define APP_KEY_POLL_MS              10U
#define APP_KEY_TASK_STACK           3072U
#define APP_KEY_TASK_PRIO            4

/* Onboard WS2812 RGB (one addressable LED, data via Q1 level shifter). */
#define APP_STATUS_LED_GPIO          42
#define APP_STATUS_LED_BRIGHTNESS    80U
#define APP_STATUS_LED_FAST_HALF_MS  100U   /* 5 Hz blink when Bluetooth is not connected */
#define APP_STATUS_LED_SLOW_HALF_MS  500U   /* 1 Hz blink when connected but not playing */
#define APP_STATUS_LED_TASK_STACK    3072U
#define APP_STATUS_LED_TASK_PRIO     2

/* ---------------------------------------------------------------------------
 * External ST7789 240x320 SPI LCD + CST816T/S capacitive touch (7-bit I2C 0x15)
 * Wired to header H1 (IO0..IO19) on WeAct ESP32-S31-A V1.0. None of these pins
 * collide with SDMMC (IO20..25), MSPI flash/PSRAM (dedicated pins 26..32),
 * USB (IO33/34), WS2812 (IO42), KEY (IO43), UART0 (IO58/59) or BOOT (IO61).
 * Pin map is the single source of truth for both drivers.
 * ------------------------------------------------------------------------- */
#define APP_LCD_SPI_HOST             1     /* SPI2_HOST on ESP32-S31 (SPI1 is flash) */
#define APP_LCD_SCLK_GPIO            2
#define APP_LCD_MOSI_GPIO            3
#define APP_LCD_CS_GPIO              4
#define APP_LCD_DC_GPIO              5
#define APP_LCD_RST_GPIO             6
#define APP_LCD_BL_GPIO              7
#define APP_LCD_BL_ON_LEVEL          1     /* module backlight is active-high */
#define APP_LCD_NATIVE_W             240   /* ST7789 native portrait geometry */
#define APP_LCD_NATIVE_H             320
#define APP_LCD_H_RES                320   /* landscape after swap_xy */
#define APP_LCD_V_RES                240
#define APP_LCD_SPI_MODE             3     /* 3 = CPOL=1,CPHA=2Edge, verified in f401re_cubemx_v3 过程记录 §13.2 */
#define APP_LCD_PCLK_HZ              (5U * 1000U * 1000U)   /* 5 MHz: slow enough for jumpers, fast enough for mode 3 */
#define APP_LCD_RGB_ORDER            0     /* 0 = RGB element order, 1 = BGR */
#define APP_LCD_INVERT_COLOR         true  /* INVON: this panel inverts; black->white/red->yellow proved it */
#define APP_LCD_X_GAP                0
#define APP_LCD_Y_GAP                0
/* Landscape orientation: swap_xy=true, mirror_x=true, mirror_y=false.
 * If the picture is rotated/mirrored on your module, flip these three. */
#define APP_LCD_SWAP_XY              true
#define APP_LCD_MIRROR_X             true
#define APP_LCD_MIRROR_Y             false
/* CST816 dedicated I2C bus (SDA/SCL), RST and optional INT. */
#define APP_TOUCH_I2C_PORT           0     /* I2C_NUM_0 */
#define APP_TOUCH_SDA_GPIO           8
#define APP_TOUCH_SCL_GPIO           9
#define APP_TOUCH_RST_GPIO           10
#define APP_TOUCH_INT_GPIO           11    /* TP_INT wired to H1 IO11 (active-low falling edge IRQ) */
#define APP_TOUCH_I2C_HZ             (400U * 1000U)
#define APP_LVGL_TASK_STACK          12288U
#define APP_LVGL_TASK_PRIO           3
#define APP_LCD_LVGL_ENABLED         1     /* full LVGL UI */
