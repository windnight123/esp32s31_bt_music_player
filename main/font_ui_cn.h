#pragma once
#include "lvgl.h"
#ifdef __cplusplus
extern "C" {
#endif
/* 16px 4bpp Source Han Sans SC/JP subset covering:
 *   - GB2312 level 1+2 (~6763 Simplified Chinese characters)
 *   - JIS X 0208 kana, punctuation and kanji (~6879 characters)
 *   - half/full width Latin punctuation and CJK symbols
 * Union: 10,501 glyphs, compressed (LV_USE_FONT_COMPRESSED=y).
 * Generated with lv_font_conv 1.5.3 from NotoSansJP-VF.ttf (SIL Open Font License 1.1).
 * Usage: fallback for Montserrat 14 / 20 used by player_ui.c. */
LV_FONT_DECLARE(font_ui_cn)
#ifdef __cplusplus
}
#endif
