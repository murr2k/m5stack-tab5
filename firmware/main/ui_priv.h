// Shared look for the status screen (ui.c) and the Wi-Fi picker (ui_wifi.c).
#pragma once

#define UI_SCR_W 1280 // logical (rotated) resolution
#define UI_SCR_H 720

#define C_BG 0x0D1117
#define C_CARD 0x161B22
#define C_RAISED 0x21262D
#define C_BORDER 0x30363D
#define C_TEXT 0xE6EDF3
#define C_MUTED 0x8B949E
#define C_GREEN 0x3FB950
#define C_AMBER 0xD29922
#define C_RED 0xF85149
#define C_BLUE 0x58A6FF
#define C_BTN_PRIMARY 0x238636
#define C_BTN_DANGER 0xB62324

#include <stdbool.h>
#include <stdint.h>
#include "lvgl.h"

// Widget helpers (ui_common.c), LVGL task only.
void ui_set_hidden(lv_obj_t *o, bool hidden);
lv_obj_t *ui_label(lv_obj_t *parent, const lv_font_t *font, uint32_t color, const char *text);
lv_obj_t *ui_box(lv_obj_t *parent);                  // plain, unstyled, not scrollable
lv_obj_t *ui_row_box(lv_obj_t *parent, int gap);     // flex row, content-sized
lv_obj_t *ui_button(lv_obj_t *parent, const char *text, uint32_t bg, lv_event_cb_t cb);
lv_obj_t *ui_overlay(void);                          // full-screen panel on the top layer
void ui_style_keyboard(lv_obj_t *kb);
void ui_style_textarea(lv_obj_t *ta);
