#include "player_ui.h"
#include <stdio.h>
#include <string.h>
#include "board_config.h"
#include "display_port.h"
#include "ui_logic.h"
#include "audio_player.h"
#include "bt_audio.h"
#include "a2dp_codec.h"
#include "music_library.h"
#include "settings_store.h"
#include "font_ui_cn.h"
#include "esp_log.h"
#include "lvgl.h"

static const char *TAG = "player_ui";

/* Palette: dark slate background with a teal accent. */
#define COL_BG        lv_color_hex(0x0B1220)
#define COL_PANEL     lv_color_hex(0x111C2E)
#define COL_PANEL_HI  lv_color_hex(0x1E2D44)
#define COL_TEXT      lv_color_hex(0xF1F5F9)
#define COL_MUTED     lv_color_hex(0x94A3B8)
#define COL_ACCENT    lv_color_hex(0x2DD4BF)
#define COL_WARN      lv_color_hex(0xF59E0B)
#define COL_ERR       lv_color_hex(0xF87171)

#define REFRESH_MS    200U
#define UI_PAD        12
#define BT_MAX_ROWS   6

static lv_font_t s_font_title_cjk;
static lv_font_t s_font_ui_cjk;

/* ---- main screen widgets ---- */
static lv_obj_t *s_main;
static lv_obj_t *s_lbl_sd, *s_lbl_bt, *s_lbl_vol, *s_lbl_state;
static lv_obj_t *s_lbl_title, *s_lbl_sub, *s_lbl_bt_info;
static lv_obj_t *s_lbl_pos, *s_lbl_dur;
static lv_obj_t *s_slider_prog;
static lv_obj_t *s_slider_vol;
static lv_obj_t *s_lbl_play;
static lv_obj_t *s_lbl_codec;
static lv_obj_t *s_lbl_bt_btn;

/* ---- bluetooth screen widgets ---- */
static lv_obj_t *s_bt;
static lv_obj_t *s_bt_lbl_title;      /* "蓝牙" */
static lv_obj_t *s_bt_lbl_status;     /* scanning / connected / idle */
static lv_obj_t *s_bt_btn_scan;       /* scan / stop scan */
static lv_obj_t *s_bt_lbl_scan;
static lv_obj_t *s_bt_btn_disc;       /* disconnect */
static lv_obj_t *s_bt_rows[BT_MAX_ROWS];   /* row buttons */
static lv_obj_t *s_bt_row_name[BT_MAX_ROWS];
static lv_obj_t *s_bt_row_sub[BT_MAX_ROWS];
static lv_obj_t *s_bt_btn_codec[3];   /* LHDC / AAC / SBC */
static lv_obj_t *s_bt_lbl_codec[3];
static bt_device_info_t s_bt_row_dev[BT_MAX_ROWS];
static int s_bt_row_count;

/* Cached view state */
static char s_last_title[256];
static char s_last_sub[128];
static char s_last_state[16];
static char s_last_bt[192];
static char s_last_codec[16];
static char s_last_pos[16];
static char s_last_bt_status[192];
static int s_last_progress = -1;
static int s_last_vol = -1;
static int s_last_sd = -1;
static int s_last_bt_connected = -1;
static int s_last_preferred = -2;
static int s_last_scanning = -1;
static int s_last_bt_screen = -1;
static uint32_t s_last_duration;
static bool s_user_dragging_vol;
static bool s_user_dragging_progress;
static uint32_t s_refresh_calls;

uint32_t player_ui_refresh_calls(void) { return s_refresh_calls; }

static void style_label(lv_obj_t *l, const lv_font_t *font, lv_color_t color)
{
    lv_obj_set_style_text_font(l, font, 0);
    lv_obj_set_style_text_color(l, color, 0);
}

static lv_obj_t *make_panel(lv_obj_t *parent, int32_t x, int32_t y, int32_t w, int32_t h, lv_color_t bg)
{
    lv_obj_t *p = lv_obj_create(parent);
    lv_obj_remove_style_all(p);
    lv_obj_set_pos(p, x, y);
    lv_obj_set_size(p, w, h);
    lv_obj_set_style_bg_color(p, bg, 0);
    lv_obj_set_style_bg_opa(p, LV_OPA_COVER, 0);
    lv_obj_set_style_radius(p, 12, 0);
    lv_obj_remove_flag(p, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_remove_flag(p, LV_OBJ_FLAG_CLICKABLE);
    return p;
}

static void style_slider(lv_obj_t *s, lv_color_t ind)
{
    lv_obj_set_style_bg_color(s, COL_PANEL_HI, LV_PART_MAIN);
    lv_obj_set_style_bg_opa(s, LV_OPA_COVER, LV_PART_MAIN);
    lv_obj_set_style_radius(s, 6, LV_PART_MAIN);
    lv_obj_set_style_bg_color(s, ind, LV_PART_INDICATOR);
    lv_obj_set_style_bg_opa(s, LV_OPA_COVER, LV_PART_INDICATOR);
    lv_obj_set_style_radius(s, 6, LV_PART_INDICATOR);
    lv_obj_set_style_bg_color(s, COL_TEXT, LV_PART_KNOB);
    lv_obj_set_style_radius(s, LV_RADIUS_CIRCLE, LV_PART_KNOB);
    lv_obj_set_style_pad_all(s, 5, LV_PART_KNOB);
}

/* ---- view switching ---- */
static void show_main_screen(void)
{
    lv_obj_add_flag(s_bt, LV_OBJ_FLAG_HIDDEN);
    lv_obj_remove_flag(s_main, LV_OBJ_FLAG_HIDDEN);
    s_last_bt_screen = 0;
}

static void show_bt_screen(void)
{
    lv_obj_add_flag(s_main, LV_OBJ_FLAG_HIDDEN);
    lv_obj_remove_flag(s_bt, LV_OBJ_FLAG_HIDDEN);
    s_last_bt_screen = 1;
    s_last_bt_status[0] = 0;
    s_last_scanning = -1;
    s_last_preferred = -2;
}

/* ================= main screen callbacks ================= */
static void on_play_clicked(lv_event_t *e) { (void)e; (void)audio_player_toggle_play_pause(); }
static void on_prev_clicked(lv_event_t *e) { (void)e; if (music_library_count() > 0) (void)audio_player_prev(); }
static void on_next_clicked(lv_event_t *e) { (void)e; if (music_library_count() > 0) (void)audio_player_next(); }
static void on_bt_clicked(lv_event_t *e) { (void)e; show_bt_screen(); }

static void on_vol_changed(lv_event_t *e)
{
    if (lv_event_get_code(e) != LV_EVENT_VALUE_CHANGED) return;
    lv_obj_t *slider = lv_event_get_target(e);
    int32_t v = lv_slider_get_value(slider);
    (void)audio_player_set_volume((int)v);
    s_last_vol = (int)v;
    lv_label_set_text_fmt(s_lbl_vol, LV_SYMBOL_VOLUME_MAX " %d", (int)v);
}
static void on_vol_released(lv_event_t *e) { (void)e; s_user_dragging_vol = false; (void)audio_player_persist_volume(); }
static void on_vol_pressed(lv_event_t *e)  { (void)e; s_user_dragging_vol = true; }

static void on_progress_changed(lv_event_t *e)
{
    lv_obj_t *sl = lv_event_get_target(e);
    int32_t pct = lv_slider_get_value(sl);
    audio_player_status_t st;
    audio_player_get_status(&st);
    uint32_t ms = ui_slider_to_ms(pct, st.duration_ms);
    char t[16];
    ui_format_time(ms, t, sizeof(t));
    lv_label_set_text(s_lbl_pos, t);
}
static void on_progress_released(lv_event_t *e)
{
    lv_obj_t *sl = lv_event_get_target(e);
    s_user_dragging_progress = false;
    s_last_progress = -1;
    audio_player_status_t st;
    audio_player_get_status(&st);
    if (st.duration_ms > 0 && (st.state == AUDIO_PLAYER_PLAYING || st.state == AUDIO_PLAYER_PAUSED)) {
        uint32_t target = ui_slider_to_ms(lv_slider_get_value(sl), st.duration_ms);
        (void)audio_player_seek(target);
    }
}
static void on_progress_pressed(lv_event_t *e) { (void)e; s_user_dragging_progress = true; }

static lv_obj_t *make_round_button(lv_obj_t *parent, int32_t x, int32_t y, int32_t size, lv_color_t bg,
                                   const char *symbol, const lv_font_t *font, lv_event_cb_t cb, lv_obj_t **out_label)
{
    lv_obj_t *btn = lv_button_create(parent);
    lv_obj_set_pos(btn, x, y);
    lv_obj_set_size(btn, size, size);
    lv_obj_set_style_radius(btn, LV_RADIUS_CIRCLE, 0);
    lv_obj_set_style_bg_color(btn, bg, 0);
    lv_obj_set_style_bg_opa(btn, LV_OPA_COVER, 0);
    lv_obj_set_style_shadow_width(btn, 0, 0);
    lv_obj_set_style_border_width(btn, 0, 0);
    lv_obj_add_event_cb(btn, cb, LV_EVENT_CLICKED, NULL);
    lv_obj_t *lbl = lv_label_create(btn);
    lv_label_set_text(lbl, symbol);
    style_label(lbl, font, COL_TEXT);
    lv_obj_center(lbl);
    if (out_label) *out_label = lbl;
    return btn;
}

/* ================= bluetooth screen callbacks ================= */
static void on_bt_back(lv_event_t *e)
{
    (void)e;
    if (bt_audio_is_stream_ready()) { /* nothing */ }
    show_main_screen();
}

static void on_bt_scan(lv_event_t *e)
{
    (void)e;
    bt_audio_status_t st;
    bt_audio_get_status(&st);
    if (st.scanning) {
        (void)bt_audio_stop_scan();
    } else {
        (void)bt_audio_start_scan(12);
    }
    s_last_scanning = -1;
    s_last_bt_status[0] = 0;
}

static void on_bt_disconnect(lv_event_t *e)
{
    (void)e;
    (void)bt_audio_disconnect();
    s_last_bt_status[0] = 0;
}

static void on_bt_row(lv_event_t *e)
{
    int idx = (int)(intptr_t)lv_event_get_user_data(e);
    if (idx < 0 || idx >= BT_MAX_ROWS || idx >= s_bt_row_count) return;
    bt_audio_status_t st;
    bt_audio_get_status(&st);
    if (st.conn_state != BT_CONN_DISCONNECTED) return;   /* busy */
    (void)bt_audio_connect(s_bt_row_dev[idx].address, s_bt_row_dev[idx].name);
    /* Keep the chosen name visible until the stack reports the peer. */
    s_last_bt_status[0] = 0;
}

static void on_bt_codec(lv_event_t *e)
{
    int idx = (int)(intptr_t)lv_event_get_user_data(e);
    static const char *names[3] = {"lhdc", "aac", "sbc"};
    if (idx < 0 || idx > 2) return;
    (void)bt_audio_set_codec(names[idx]);
    s_last_preferred = -2;
    s_last_bt_status[0] = 0;
}

/* ================= main screen build ================= */
static void build_main_screen(lv_obj_t *scr)
{
    s_main = lv_obj_create(scr);
    lv_obj_remove_style_all(s_main);
    lv_obj_set_pos(s_main, 0, 0);
    lv_obj_set_size(s_main, APP_LCD_H_RES, APP_LCD_V_RES);
    lv_obj_set_style_bg_color(s_main, COL_BG, 0);
    lv_obj_set_style_bg_opa(s_main, LV_OPA_COVER, 0);
    lv_obj_remove_flag(s_main, LV_OBJ_FLAG_SCROLLABLE);

    /* -------- status bar -------- */
    s_lbl_sd = lv_label_create(s_main);
    lv_obj_set_pos(s_lbl_sd, UI_PAD, 7);
    style_label(s_lbl_sd, &s_font_ui_cjk, COL_ACCENT);
    lv_label_set_text(s_lbl_sd, LV_SYMBOL_SD_CARD " --");

    s_lbl_bt = lv_label_create(s_main);
    lv_obj_set_pos(s_lbl_bt, 76, 7);
    lv_obj_set_width(s_lbl_bt, 140);
    lv_label_set_long_mode(s_lbl_bt, LV_LABEL_LONG_DOT);
    style_label(s_lbl_bt, &s_font_ui_cjk, COL_MUTED);
    lv_label_set_text(s_lbl_bt, LV_SYMBOL_BLUETOOTH " off");

    s_lbl_vol = lv_label_create(s_main);
    lv_obj_set_width(s_lbl_vol, 68);
    lv_obj_set_style_text_align(s_lbl_vol, LV_TEXT_ALIGN_RIGHT, 0);
    lv_obj_set_pos(s_lbl_vol, APP_LCD_H_RES - UI_PAD - 68, 7);
    style_label(s_lbl_vol, &s_font_ui_cjk, COL_MUTED);
    lv_label_set_text(s_lbl_vol, LV_SYMBOL_VOLUME_MAX " 60");

    /* -------- now playing panel --------
     * Leave the rightmost 34 px for the vertical volume slider and a gap. */
    const int32_t vol_area_w = 30;
    const int32_t npw = APP_LCD_H_RES - 2 * UI_PAD - vol_area_w - 8;
    lv_obj_t *np = make_panel(s_main, UI_PAD, 32, npw, 122, COL_PANEL);

    s_lbl_state = lv_label_create(np);
    lv_obj_set_pos(s_lbl_state, 14, 8);
    style_label(s_lbl_state, &s_font_ui_cjk, COL_ACCENT);
    lv_label_set_text(s_lbl_state, "STOPPED");

    s_lbl_bt_info = lv_label_create(np);
    lv_obj_set_width(s_lbl_bt_info, 130);
    lv_obj_set_style_text_align(s_lbl_bt_info, LV_TEXT_ALIGN_RIGHT, 0);
    lv_obj_set_pos(s_lbl_bt_info, npw - 14 - 130, 8);
    style_label(s_lbl_bt_info, &s_font_ui_cjk, COL_MUTED);
    lv_label_set_text(s_lbl_bt_info, "no link");

    s_lbl_title = lv_label_create(np);
    lv_obj_set_pos(s_lbl_title, 14, 28);
    lv_obj_set_size(s_lbl_title, npw - 28, 28);
    lv_label_set_long_mode(s_lbl_title, LV_LABEL_LONG_SCROLL_CIRCULAR);
    lv_obj_set_style_anim_duration(s_lbl_title, 6000, 0);
    lv_obj_set_style_text_align(s_lbl_title, LV_TEXT_ALIGN_LEFT, 0);
    style_label(s_lbl_title, &s_font_title_cjk, COL_TEXT);
    lv_label_set_text(s_lbl_title, "No track");

    s_lbl_sub = lv_label_create(np);
    lv_obj_set_pos(s_lbl_sub, 14, 56);
    lv_obj_set_width(s_lbl_sub, npw - 28);
    lv_label_set_long_mode(s_lbl_sub, LV_LABEL_LONG_DOT);
    style_label(s_lbl_sub, &s_font_ui_cjk, COL_MUTED);
    lv_label_set_text(s_lbl_sub, "microSD");

    s_slider_prog = lv_slider_create(np);
    lv_obj_set_pos(s_slider_prog, 14, 82);
    lv_obj_set_size(s_slider_prog, npw - 28, 10);
    lv_slider_set_range(s_slider_prog, 0, 100);
    lv_slider_set_value(s_slider_prog, 0, LV_ANIM_OFF);
    style_slider(s_slider_prog, COL_ACCENT);
    lv_obj_add_event_cb(s_slider_prog, on_progress_pressed, LV_EVENT_PRESSED, NULL);
    lv_obj_add_event_cb(s_slider_prog, on_progress_changed, LV_EVENT_VALUE_CHANGED, NULL);
    lv_obj_add_event_cb(s_slider_prog, on_progress_released, LV_EVENT_RELEASED, NULL);

    s_lbl_pos = lv_label_create(np);
    lv_obj_set_pos(s_lbl_pos, 14, 98);
    style_label(s_lbl_pos, &lv_font_montserrat_12, COL_MUTED);
    lv_label_set_text(s_lbl_pos, "00:00");

    s_lbl_dur = lv_label_create(np);
    lv_obj_set_width(s_lbl_dur, 80);
    lv_obj_set_style_text_align(s_lbl_dur, LV_TEXT_ALIGN_RIGHT, 0);
    lv_obj_set_pos(s_lbl_dur, npw - 14 - 80, 98);
    style_label(s_lbl_dur, &lv_font_montserrat_12, COL_MUTED);
    lv_label_set_text(s_lbl_dur, "00:00");

    /* -------- transport row (y 162..224) -------- */
    /* prev / play / next / [蓝牙] inside the narrower panel width. */
    lv_obj_t *prev = make_round_button(s_main, 14, 166, 50, COL_PANEL_HI, LV_SYMBOL_PREV, &lv_font_montserrat_24, on_prev_clicked, NULL);
    (void)prev;
    lv_obj_t *play = make_round_button(s_main, 68, 164, 54, COL_ACCENT, LV_SYMBOL_PLAY, &lv_font_montserrat_24, on_play_clicked, &s_lbl_play);
    (void)play;
    lv_obj_set_style_text_color(s_lbl_play, lv_color_hex(0x042F2E), 0);
    lv_obj_t *next = make_round_button(s_main, 126, 166, 50, COL_PANEL_HI, LV_SYMBOL_NEXT, &lv_font_montserrat_24, on_next_clicked, NULL);
    (void)next;

    /* 蓝牙 button */
    lv_obj_t *btbtn = lv_button_create(s_main);
    lv_obj_set_pos(btbtn, 182, 166);
    lv_obj_set_size(btbtn, 98, 48);
    lv_obj_set_style_radius(btbtn, 12, 0);
    lv_obj_set_style_bg_color(btbtn, COL_PANEL_HI, 0);
    lv_obj_set_style_bg_opa(btbtn, LV_OPA_COVER, 0);
    lv_obj_set_style_shadow_width(btbtn, 0, 0);
    lv_obj_set_style_border_width(btbtn, 0, 0);
    lv_obj_add_event_cb(btbtn, on_bt_clicked, LV_EVENT_CLICKED, NULL);
    s_lbl_bt_btn = lv_label_create(btbtn);
    lv_label_set_text(s_lbl_bt_btn, LV_SYMBOL_BLUETOOTH " 蓝牙");
    style_label(s_lbl_bt_btn, &s_font_ui_cjk, COL_TEXT);
    lv_obj_center(s_lbl_bt_btn);

    /* -------- vertical volume slider on the far right --------
     * x = APP_LCD_H_RES - UI_PAD - 24 = 284; the panel/progress bar ends at
     * npw + UI_PAD = 280, leaving a visible gap before the slider. */
    const int32_t vol_x = APP_LCD_H_RES - UI_PAD - 24;
    s_slider_vol = lv_slider_create(s_main);
    lv_slider_set_orientation(s_slider_vol, LV_SLIDER_ORIENTATION_VERTICAL);
    lv_obj_set_pos(s_slider_vol, vol_x, 32);
    lv_obj_set_size(s_slider_vol, 22, 176);
    lv_slider_set_range(s_slider_vol, 0, 100);
    lv_slider_set_value(s_slider_vol, 60, LV_ANIM_OFF);
    style_slider(s_slider_vol, COL_WARN);
    lv_obj_add_event_cb(s_slider_vol, on_vol_changed, LV_EVENT_VALUE_CHANGED, NULL);
    lv_obj_add_event_cb(s_slider_vol, on_vol_pressed, LV_EVENT_PRESSED, NULL);
    lv_obj_add_event_cb(s_slider_vol, on_vol_released, LV_EVENT_RELEASED, NULL);
}

/* ================= bluetooth screen build ================= */
static void build_bt_screen(lv_obj_t *scr)
{
    s_bt = lv_obj_create(scr);
    lv_obj_remove_style_all(s_bt);
    lv_obj_set_pos(s_bt, 0, 0);
    lv_obj_set_size(s_bt, APP_LCD_H_RES, APP_LCD_V_RES);
    lv_obj_set_style_bg_color(s_bt, COL_BG, 0);
    lv_obj_set_style_bg_opa(s_bt, LV_OPA_COVER, 0);
    lv_obj_remove_flag(s_bt, LV_OBJ_FLAG_SCROLLABLE);

    /* top bar: back button + title + status text */
    lv_obj_t *back = lv_button_create(s_bt);
    lv_obj_set_pos(back, 10, 6);
    lv_obj_set_size(back, 42, 30);
    lv_obj_set_style_radius(back, 8, 0);
    lv_obj_set_style_bg_color(back, COL_PANEL_HI, 0);
    lv_obj_set_style_shadow_width(back, 0, 0);
    lv_obj_set_style_border_width(back, 0, 0);
    lv_obj_add_event_cb(back, on_bt_back, LV_EVENT_CLICKED, NULL);
    lv_obj_t *bl = lv_label_create(back);
    lv_label_set_text(bl, LV_SYMBOL_LEFT);
    style_label(bl, &lv_font_montserrat_20, COL_TEXT);
    lv_obj_center(bl);

    s_bt_lbl_title = lv_label_create(s_bt);
    lv_obj_set_pos(s_bt_lbl_title, 60, 12);
    lv_label_set_text(s_bt_lbl_title, LV_SYMBOL_BLUETOOTH " 蓝牙设备");
    style_label(s_bt_lbl_title, &s_font_title_cjk, COL_TEXT);

    s_bt_lbl_status = lv_label_create(s_bt);
    lv_obj_set_pos(s_bt_lbl_status, 60, 38);
    lv_obj_set_width(s_bt_lbl_status, 250);
    lv_label_set_long_mode(s_bt_lbl_status, LV_LABEL_LONG_DOT);
    style_label(s_bt_lbl_status, &s_font_ui_cjk, COL_MUTED);
    lv_label_set_text(s_bt_lbl_status, "未连接");

    /* action buttons: scan + disconnect */
    s_bt_btn_scan = lv_button_create(s_bt);
    lv_obj_set_pos(s_bt_btn_scan, 10, 62);
    lv_obj_set_size(s_bt_btn_scan, 108, 36);
    lv_obj_set_style_bg_color(s_bt_btn_scan, COL_ACCENT, 0);
    lv_obj_set_style_shadow_width(s_bt_btn_scan, 0, 0);
    lv_obj_set_style_border_width(s_bt_btn_scan, 0, 0);
    lv_obj_add_event_cb(s_bt_btn_scan, on_bt_scan, LV_EVENT_CLICKED, NULL);
    s_bt_lbl_scan = lv_label_create(s_bt_btn_scan);
    lv_label_set_text(s_bt_lbl_scan, "扫描");
    style_label(s_bt_lbl_scan, &s_font_ui_cjk, lv_color_hex(0x042F2E));
    lv_obj_center(s_bt_lbl_scan);

    s_bt_btn_disc = lv_button_create(s_bt);
    lv_obj_set_pos(s_bt_btn_disc, 128, 62);
    lv_obj_set_size(s_bt_btn_disc, 108, 36);
    lv_obj_set_style_bg_color(s_bt_btn_disc, COL_PANEL_HI, 0);
    lv_obj_set_style_shadow_width(s_bt_btn_disc, 0, 0);
    lv_obj_set_style_border_width(s_bt_btn_disc, 0, 0);
    lv_obj_add_event_cb(s_bt_btn_disc, on_bt_disconnect, LV_EVENT_CLICKED, NULL);
    lv_obj_t *dl = lv_label_create(s_bt_btn_disc);
    lv_label_set_text(dl, "断开");
    style_label(dl, &s_font_ui_cjk, COL_TEXT);
    lv_obj_center(dl);

    /* device list rows */
    for (int i = 0; i < BT_MAX_ROWS; i++) {
        lv_obj_t *row = lv_button_create(s_bt);
        lv_obj_set_pos(row, 10, 106 + i * 18);
        lv_obj_set_size(row, 300, 17);
        lv_obj_set_style_radius(row, 4, 0);
        lv_obj_set_style_bg_color(row, (i % 2) ? COL_PANEL : COL_BG, 0);
        lv_obj_set_style_bg_opa(row, LV_OPA_COVER, 0);
        lv_obj_set_style_shadow_width(row, 0, 0);
        lv_obj_set_style_border_width(row, 0, 0);
        lv_obj_set_style_pad_all(row, 0, 0);
        lv_obj_add_event_cb(row, on_bt_row, LV_EVENT_CLICKED, (void *)(intptr_t)i);
        lv_obj_add_flag(row, LV_OBJ_FLAG_HIDDEN);
        s_bt_rows[i] = row;
        s_bt_row_name[i] = lv_label_create(row);
        lv_obj_set_pos(s_bt_row_name[i], 4, 0);
        lv_obj_set_width(s_bt_row_name[i], 200);
        lv_label_set_long_mode(s_bt_row_name[i], LV_LABEL_LONG_DOT);
        style_label(s_bt_row_name[i], &s_font_ui_cjk, COL_TEXT);
        s_bt_row_sub[i] = lv_label_create(row);
        lv_obj_set_width(s_bt_row_sub[i], 90);
        lv_obj_set_style_text_align(s_bt_row_sub[i], LV_TEXT_ALIGN_RIGHT, 0);
        lv_obj_set_pos(s_bt_row_sub[i], 206, 0);
        style_label(s_bt_row_sub[i], &lv_font_montserrat_12, COL_MUTED);
    }

    /* protocol selector: 3 buttons at bottom */
    static const char *cnames[3] = {"LHDC", "AAC", "SBC"};
    for (int i = 0; i < 3; i++) {
        lv_obj_t *b = lv_button_create(s_bt);
        lv_obj_set_pos(b, 10 + i * 102, 204);
        lv_obj_set_size(b, 96, 30);
        lv_obj_set_style_radius(b, 8, 0);
        lv_obj_set_style_shadow_width(b, 0, 0);
        lv_obj_set_style_border_width(b, 0, 0);
        lv_obj_add_event_cb(b, on_bt_codec, LV_EVENT_CLICKED, (void *)(intptr_t)i);
        s_bt_btn_codec[i] = b;
        lv_obj_t *l = lv_label_create(b);
        lv_label_set_text(l, cnames[i]);
        style_label(l, &s_font_ui_cjk, COL_TEXT);
        lv_obj_center(l);
        s_bt_lbl_codec[i] = l;
    }

    /* start hidden */
    lv_obj_add_flag(s_bt, LV_OBJ_FLAG_HIDDEN);
}

static const char *state_display_name(audio_player_state_t s)
{
    switch (s) {
    case AUDIO_PLAYER_PLAYING: return "PLAYING";
    case AUDIO_PLAYER_PAUSED: return "PAUSED";
    case AUDIO_PLAYER_ERROR: return "ERROR";
    default: return "STOPPED";
    }
}

/* Do not re-set identical text every 200 ms: lv_label_set_text invalidates the
 * label and triggers a full glyph re-render (huge CJK fallback font, 5 MHz
 * SPI). On the BT screen this used to keep LVGL busy for >1 s at a time. */
static void label_set_if_changed(lv_obj_t *lbl, const char *text)
{
    const char *cur = lv_label_get_text(lbl);
    if (cur == NULL || strcmp(cur, text) != 0) lv_label_set_text(lbl, text);
}

/* refresh the bluetooth screen */
static void refresh_bt_screen(bt_audio_status_t *bt, bool connected)
{
    if (bt->scanning) {
        snprintf(s_last_bt_status, sizeof(s_last_bt_status), "扫描中...");
    } else if (connected) {
        snprintf(s_last_bt_status, sizeof(s_last_bt_status), "已连接: %s", bt->peer_name[0] ? bt->peer_name : bt->peer_address);
    } else if (bt->conn_state == BT_CONN_CONNECTING) {
        snprintf(s_last_bt_status, sizeof(s_last_bt_status), "连接中: %s", bt->peer_name[0] ? bt->peer_name : bt->peer_address);
    } else {
        snprintf(s_last_bt_status, sizeof(s_last_bt_status), "未连接 - 点扫描搜索耳机");
    }
    label_set_if_changed(s_bt_lbl_status, s_last_bt_status);

    const char *scan_txt = bt->scanning ? "停止" : "扫描";
    label_set_if_changed(s_bt_lbl_scan, scan_txt);
    lv_obj_set_style_bg_color(s_bt_btn_scan, bt->scanning ? COL_WARN : COL_ACCENT, 0);

    /* Fill rows: during scan show scanned devices; otherwise show remembered devices.
     * Buffers are static to keep them off the 8 KB LVGL task stack. */
    static bt_device_info_t devs[APP_MAX_SCAN_DEVICES];
    int n = 0;
    if (bt->scanning || bt->conn_state == BT_CONN_DISCONNECTED) {
        size_t cnt = bt_audio_get_devices(devs, APP_MAX_SCAN_DEVICES);
        n = (int)cnt;
    }
    if (n == 0 && !bt->scanning) {
        static settings_bt_device_t saved[BT_MAX_ROWS];
        int sn = settings_store_get_devices(saved, BT_MAX_ROWS);
        for (int i = 0; i < sn && i < BT_MAX_ROWS; i++) {
            memset(&devs[i], 0, sizeof(devs[i]));
            memcpy(devs[i].address, saved[i].address, sizeof(devs[i].address));
            memcpy(devs[i].name, saved[i].name, sizeof(devs[i].name));
            devs[i].address[sizeof(devs[i].address) - 1] = '\0';
            devs[i].name[sizeof(devs[i].name) - 1] = '\0';
            devs[i].has_name = saved[i].name[0] != 0;
        }
        n = sn;
    }
    if (n > BT_MAX_ROWS) n = BT_MAX_ROWS;
    s_bt_row_count = n;
    if (bt->scanning) {
        char st[64];
        snprintf(st, sizeof(st), "扫描中... (%d 台)", n);
        label_set_if_changed(s_bt_lbl_status, st);
    }
    for (int i = 0; i < BT_MAX_ROWS; i++) {
        if (i < n) {
            s_bt_row_dev[i] = devs[i];
            const char *nm = devs[i].name[0] ? devs[i].name : devs[i].address;
            label_set_if_changed(s_bt_row_name[i], nm);
            label_set_if_changed(s_bt_row_sub[i], devs[i].address);
            if (lv_obj_has_flag(s_bt_rows[i], LV_OBJ_FLAG_HIDDEN)) lv_obj_remove_flag(s_bt_rows[i], LV_OBJ_FLAG_HIDDEN);
        } else {
            if (!lv_obj_has_flag(s_bt_rows[i], LV_OBJ_FLAG_HIDDEN)) lv_obj_add_flag(s_bt_rows[i], LV_OBJ_FLAG_HIDDEN);
        }
    }

    /* Preferred codec buttons highlight */
    bt_codec_t pref = a2dp_codec_get_wanted();
    int pidx = (pref == BT_CODEC_LHDC) ? 0 : (pref == BT_CODEC_AAC ? 1 : 2);
    if (pidx != s_last_preferred) {
        s_last_preferred = pidx;
        for (int i = 0; i < 3; i++) {
            lv_obj_set_style_bg_color(s_bt_btn_codec[i], (i == pidx) ? COL_ACCENT : COL_PANEL_HI, 0);
            lv_obj_set_style_text_color(s_bt_lbl_codec[i], (i == pidx) ? lv_color_hex(0x042F2E) : COL_TEXT, 0);
        }
    }
}

static void refresh_ui(lv_timer_t *t)
{
    (void)t;
    s_refresh_calls++;
    music_library_status_t lib;
    music_library_get_status(&lib);
    audio_player_status_t ap;
    audio_player_get_status(&ap);
    bt_audio_status_t bt;
    bt_audio_get_status(&bt);

    bool connected = bt.conn_state == BT_CONN_CONNECTED;

    if (s_last_bt_screen == 1) {
        refresh_bt_screen(&bt, connected);
        return;
    }

    /* SD status */
    if ((int)lib.mounted != s_last_sd) {
        s_last_sd = (int)lib.mounted;
        lv_label_set_text_fmt(s_lbl_sd, LV_SYMBOL_SD_CARD " %s", lib.mounted ? "SD" : "NO");
        lv_obj_set_style_text_color(s_lbl_sd, lib.mounted ? COL_ACCENT : COL_ERR, 0);
    }

    /* Bluetooth status bar + badge */
    if ((int)connected != s_last_bt_connected) {
        s_last_bt_connected = (int)connected;
        lv_obj_set_style_text_color(s_lbl_bt, connected ? COL_ACCENT : COL_MUTED, 0);
    }
    char btbuf[192];
    if (!bt.initialized) {
        snprintf(btbuf, sizeof(btbuf), "BT N/A");
    } else if (connected) {
        snprintf(btbuf, sizeof(btbuf), "%s", bt.peer_name[0] ? bt.peer_name : "Headphones");
    } else if (bt.scanning) {
        snprintf(btbuf, sizeof(btbuf), "Scanning...");
    } else if (bt.conn_state == BT_CONN_CONNECTING) {
        snprintf(btbuf, sizeof(btbuf), "Connecting...");
    } else {
        snprintf(btbuf, sizeof(btbuf), "BT off");
    }
    if (strcmp(btbuf, s_last_bt) != 0) {
        snprintf(s_last_bt, sizeof(s_last_bt), "%s", btbuf);
        lv_label_set_text_fmt(s_lbl_bt, LV_SYMBOL_BLUETOOTH " %s", s_last_bt);
        lv_label_set_text(s_lbl_bt_info, connected ? (bt.codec_ready ? "linked" : "pairing") :
                         (bt.conn_state == BT_CONN_CONNECTING ? "linking" : "no link"));
    }

    /* State text + play/pause icon */
    const char *sn = state_display_name(ap.state);
    if (strcmp(sn, s_last_state) != 0) {
        snprintf(s_last_state, sizeof(s_last_state), "%s", sn);
        lv_label_set_text(s_lbl_state, sn);
        lv_color_t c = ap.state == AUDIO_PLAYER_PLAYING ? COL_ACCENT :
                       ap.state == AUDIO_PLAYER_ERROR ? COL_ERR : COL_WARN;
        lv_obj_set_style_text_color(s_lbl_state, c, 0);
        const char *sym = (ap.state == AUDIO_PLAYER_PLAYING) ? LV_SYMBOL_PAUSE : LV_SYMBOL_PLAY;
        lv_label_set_text(s_lbl_play, sym);
    }

    /* Title */
    const char *title = ap.title[0] ? ap.title : (lib.mounted ? "Select a track" : "No microSD card");
    if (strcmp(title, s_last_title) != 0) {
        snprintf(s_last_title, sizeof(s_last_title), "%s", title);
        lv_label_set_text(s_lbl_title, s_last_title);
    }

    /* Subtitle: track index / total + format + sample rate + channels */
    char sub[128];
    if (ap.track_index >= 0 && lib.track_count > 0) {
        snprintf(sub, sizeof(sub), "%d/%u  %s  %u Hz  %uch", (int)ap.track_index + 1, (unsigned)lib.track_count,
                 ap.format[0] ? ap.format : "-", (unsigned)ap.sample_rate, (unsigned)ap.channels);
    } else {
        snprintf(sub, sizeof(sub), "%s", lib.mounted ? (lib.track_count ? "Ready to play" : "No music files") : "Insert FAT32 microSD");
    }
    if (strcmp(sub, s_last_sub) != 0) {
        snprintf(s_last_sub, sizeof(s_last_sub), "%s", sub);
        lv_label_set_text(s_lbl_sub, s_last_sub);
    }

    /* Progress slider + times */
    if (ap.duration_ms != s_last_duration) {
        s_last_duration = ap.duration_ms;
        char d[16];
        ui_format_time(ap.duration_ms, d, sizeof(d));
        lv_label_set_text(s_lbl_dur, d);
    }
    if (!s_user_dragging_progress) {
        int32_t v = ui_ms_to_slider(ap.position_ms, ap.duration_ms);
        if (v != s_last_progress) {
            s_last_progress = v;
            lv_slider_set_value(s_slider_prog, v, LV_ANIM_OFF);
        }
        char p[16];
        ui_format_time(ap.position_ms, p, sizeof(p));
        if (strcmp(p, s_last_pos) != 0) {
            snprintf(s_last_pos, sizeof(s_last_pos), "%s", p);
            lv_label_set_text(s_lbl_pos, s_last_pos);
        }
    }

    /* Volume */
    if (!s_user_dragging_vol && ap.volume != s_last_vol) {
        s_last_vol = ap.volume;
        lv_slider_set_value(s_slider_vol, ap.volume, LV_ANIM_OFF);
        lv_label_set_text_fmt(s_lbl_vol, LV_SYMBOL_VOLUME_MAX " %d", ap.volume);
    }

    /* Codec text and 蓝牙 button reflects connected state */
    (void)s_lbl_codec;
}

esp_err_t player_ui_init(void)
{
    /* Copy built-in fonts so a CJK fallback can be attached without touching
     * LVGL's const instances. */
    s_font_ui_cjk = lv_font_montserrat_14;
    s_font_ui_cjk.fallback = &font_ui_cn;
    s_font_title_cjk = lv_font_montserrat_20;
    s_font_title_cjk.fallback = &font_ui_cn;

    lv_obj_t *scr = lv_screen_active();
    if (scr == NULL) return ESP_ERR_INVALID_STATE;
    build_main_screen(scr);
    build_bt_screen(scr);

    memset(s_last_title, 0, sizeof(s_last_title));
    memset(s_last_sub, 0, sizeof(s_last_sub));
    memset(s_last_state, 0, sizeof(s_last_state));
    memset(s_last_bt, 0, sizeof(s_last_bt));
    memset(s_last_bt_status, 0, sizeof(s_last_bt_status));
    memset(s_last_pos, 0, sizeof(s_last_pos));
    s_last_progress = -1;
    s_last_vol = -1;
    s_last_sd = -1;
    s_last_bt_connected = -1;
    s_last_preferred = -2;
    s_last_scanning = -1;
    s_last_bt_screen = 0;
    s_last_duration = 0xFFFFFFFFU;
    s_user_dragging_vol = false;
    s_user_dragging_progress = false;
    s_refresh_calls = 0;

    /* Start on the main screen */
    lv_obj_remove_flag(s_main, LV_OBJ_FLAG_HIDDEN);
    lv_obj_add_flag(s_bt, LV_OBJ_FLAG_HIDDEN);

    /* Fill initial values once */
    refresh_ui(NULL);
    lv_timer_t *timer = lv_timer_create(refresh_ui, REFRESH_MS, NULL);
    if (timer == NULL) return ESP_ERR_NO_MEM;
    ESP_LOGI(TAG, "player UI created (main + bluetooth screens)");
    return ESP_OK;
}
