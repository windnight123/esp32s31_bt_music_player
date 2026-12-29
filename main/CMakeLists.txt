idf_component_register(
    SRCS "app_main.c" "protocol.c" "audio_player.c" "bt_audio.c"
         "music_library.c" "wav_reader.c" "pcm_ring.c" "resampler.c"
         "a2dp_codec.c" "status_led.c" "usb_drive.c"
         "key_logic.c" "key_button.c"
         "ui_logic.c" "touch_cst816.c" "touch_cst816_parse.c" "display_port.c" "player_ui.c"
         "bt_codec_policy.c" "settings_store.c" "font_ui_cn.c"
    INCLUDE_DIRS "."
    REQUIRES espressif__cjson bt nvs_flash fatfs sdmmc vfs esp_driver_sdmmc
             esp_driver_usb_serial_jtag esp_timer esp_system heap minimp3 dr_flac
             espressif__esp_audio_codec lhdcv5_enc esp_driver_rmt esp_driver_gpio
             esp_tinyusb esp_lcd esp_driver_spi esp_driver_i2c lvgl__lvgl nvs_flash
)
