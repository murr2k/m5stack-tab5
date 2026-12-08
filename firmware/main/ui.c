#include "ui.h"

#include <stdio.h>
#include <string.h>
#include <time.h>

#include "bsp/m5stack_tab5.h"
#include "bsp/touch.h"
#include "esp_app_desc.h"
#include "esp_chip_info.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "lvgl.h"

#include "devname.h"
#include "power.h"
#include "status.h"
#include "ui_priv.h"
#include "bench.h"
#include "game_maze.h"
#include "disp_pipe.h"
#include "esp_lvgl_port.h"
#include "perf.h"
#include "touch.h"
#include "ui_devname.h"
#include "ui_energy.h"
#include "ui_tailnet.h"
#include "ui_firmware.h"
#include "tailnet.h"
#include "sdcard.h"
#include "ui_wifi.h"

static const char *TAG = "ui";

// Montserrat Medium (SIL OFL, main/fonts/) for the large clock via TinyTTF.
extern const uint8_t s_ttf_start[] asm("_binary_Montserrat_Medium_ttf_start");
extern const uint8_t s_ttf_end[] asm("_binary_Montserrat_Medium_ttf_end");

// Logical (rotated) resolution and grid. Palette in ui_priv.h.
#define SCR_W UI_SCR_W
#define SCR_H UI_SCR_H
#define PAD 24
#define GAP 16
#define HERO_Y 72
#define HERO_H 280
#define WIFI_W 480
#define ROW_Y (HERO_Y + HERO_H + GAP)
#define ROW_H (SCR_H - PAD - ROW_Y)
#define CARD_W ((SCR_W - 2 * PAD - 3 * GAP) / 4)

#define CLOCK_PX 160

// Battery bar span (2S pack: protection at 6.0 V, full at 8.4 V).
#define BATT_V_LO 6.4f
#define BATT_V_HI 8.4f

static struct {
    lv_obj_t *wifi_chip, *batt_chip;
    lv_obj_t *clock, *seconds, *date, *sync;
    lv_obj_t *wifi_ip, *wifi_line, *wifi_bar, *wifi_rssi, *wifi_gw;
    lv_obj_t *batt_v, *batt_bar, *batt_state, *batt_note;
    lv_obj_t *iso_big, *iso_line;
    lv_obj_t *sys_up, *sys_heap, *sys_chip, *sys_sd;
    lv_obj_t *ts_big, *ts_ip, *ts_peers, *ts_echo;
} w;

static char s_chip_line[48];

// Swipe between the tiles: status, maze, power (the bench swipes 0 <-> 1).
#define N_TILES 3
static lv_obj_t *s_tv, *s_tile_maze, *s_tile_power, *s_dots[N_TILES];

static lv_obj_t *label(lv_obj_t *parent, const lv_font_t *font, uint32_t color, const char *text)
{
    lv_obj_t *l = lv_label_create(parent);
    lv_obj_set_style_text_font(l, font, 0);
    lv_obj_set_style_text_color(l, lv_color_hex(color), 0);
    lv_label_set_text(l, text);
    return l;
}

// Only touch LVGL when something changed, so idle seconds redraw nothing
// beyond the clock.
static void set_text(lv_obj_t *l, const char *text)
{
    if (strcmp(lv_label_get_text(l), text) != 0) {
        lv_label_set_text(l, text);
    }
}

static void set_color(lv_obj_t *obj, uint32_t color, lv_part_t part)
{
    lv_color_t c = lv_color_hex(color);
    if (part == LV_PART_MAIN) {
        if (!lv_color_eq(lv_obj_get_style_text_color(obj, LV_PART_MAIN), c)) {
            lv_obj_set_style_text_color(obj, c, LV_PART_MAIN);
        }
    } else if (!lv_color_eq(lv_obj_get_style_bg_color(obj, part), c)) {
        lv_obj_set_style_bg_color(obj, c, part);
    }
}

static lv_obj_t *column(lv_obj_t *parent, int pad_row)
{
    lv_obj_t *c = lv_obj_create(parent);
    lv_obj_remove_style_all(c);
    lv_obj_remove_flag(c, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_flex_flow(c, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_style_pad_row(c, pad_row, 0);
    lv_obj_set_size(c, LV_SIZE_CONTENT, LV_SIZE_CONTENT);
    return c;
}

static lv_obj_t *card(lv_obj_t *parent, int x, int y, int wd, int h, const char *title)
{
    lv_obj_t *c = lv_obj_create(parent);
    lv_obj_remove_style_all(c);
    lv_obj_remove_flag(c, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_pos(c, x, y);
    lv_obj_set_size(c, wd, h);
    lv_obj_set_style_bg_color(c, lv_color_hex(C_CARD), 0);
    lv_obj_set_style_bg_opa(c, LV_OPA_COVER, 0);
    lv_obj_set_style_radius(c, 16, 0);
    lv_obj_set_style_border_color(c, lv_color_hex(C_BORDER), 0);
    lv_obj_set_style_border_width(c, 1, 0);
    lv_obj_set_style_pad_all(c, 22, 0);
    lv_obj_set_flex_flow(c, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_style_pad_row(c, 12, 0);
    lv_obj_t *t = label(c, &lv_font_montserrat_20, C_MUTED, title);
    lv_obj_set_style_text_letter_space(t, 2, 0);
    lv_obj_set_style_pad_bottom(t, 6, 0);
    return c;
}

static lv_obj_t *bar(lv_obj_t *parent, int wd)
{
    lv_obj_t *b = lv_bar_create(parent);
    lv_obj_set_size(b, wd, 10);
    lv_bar_set_range(b, 0, 100);
    lv_obj_set_style_bg_color(b, lv_color_hex(C_BORDER), LV_PART_MAIN);
    lv_obj_set_style_bg_opa(b, LV_OPA_COVER, LV_PART_MAIN);
    lv_obj_set_style_bg_color(b, lv_color_hex(C_BLUE), LV_PART_INDICATOR);
    lv_obj_set_style_radius(b, 5, LV_PART_MAIN);
    lv_obj_set_style_radius(b, 5, LV_PART_INDICATOR);
    return b;
}

// Makes a card one tap target: the card takes the click, its children don't.
static void clear_clickable(lv_obj_t *o)
{
    uint32_t n = lv_obj_get_child_count(o);
    for (uint32_t i = 0; i < n; i++) {
        lv_obj_t *c = lv_obj_get_child(o, i);
        lv_obj_remove_flag(c, LV_OBJ_FLAG_CLICKABLE);
        clear_clickable(c);
    }
}

static void on_wifi_card(lv_event_t *e)
{
    (void)e;
    lv_point_t p;
    lv_indev_get_point(lv_indev_active(), &p);
    ESP_LOGI(TAG, "Wi-Fi tile tapped at %d,%d", (int)p.x, (int)p.y);
    ui_wifi_picker_open();
}

static void on_rename(lv_event_t *e)
{
    (void)e;
    ui_devname_open();
}

static void on_tailnet_card(lv_event_t *e)
{
    (void)e;
    ui_tailnet_open();
}

static void on_system_card(lv_event_t *e)
{
    (void)e;
    ui_firmware_open();
}

// Makes o tappable with a pressed look, children not tappable.
static void make_tappable(lv_obj_t *o, lv_event_cb_t cb)
{
    lv_obj_add_flag(o, LV_OBJ_FLAG_CLICKABLE);
    clear_clickable(o);
    lv_obj_set_style_bg_color(o, lv_color_hex(C_RAISED), LV_STATE_PRESSED);
    lv_obj_add_event_cb(o, cb, LV_EVENT_CLICKED, NULL);
}

static void set_dots(int active)
{
    for (int i = 0; i < N_TILES; i++) {
        lv_obj_set_style_bg_color(s_dots[i], lv_color_hex(i == active ? C_TEXT : C_BORDER), 0);
        lv_obj_set_width(s_dots[i], i == active ? 26 : 10);
    }
}

static void build_dots(lv_obj_t *scr)
{
    lv_obj_t *row = lv_obj_create(scr);
    lv_obj_remove_style_all(row);
    lv_obj_remove_flag(row, LV_OBJ_FLAG_SCROLLABLE | LV_OBJ_FLAG_CLICKABLE);
    lv_obj_set_size(row, LV_SIZE_CONTENT, 10);
    lv_obj_set_flex_flow(row, LV_FLEX_FLOW_ROW);
    lv_obj_set_style_pad_column(row, 10, 0);
    lv_obj_align(row, LV_ALIGN_BOTTOM_MID, 0, -6);
    for (int i = 0; i < N_TILES; i++) {
        s_dots[i] = lv_obj_create(row);
        lv_obj_remove_style_all(s_dots[i]);
        lv_obj_remove_flag(s_dots[i], LV_OBJ_FLAG_CLICKABLE);
        lv_obj_set_size(s_dots[i], 10, 10);
        lv_obj_set_style_radius(s_dots[i], LV_RADIUS_CIRCLE, 0);
        lv_obj_set_style_bg_opa(s_dots[i], LV_OPA_COVER, 0);
    }
    set_dots(0);
}

static void on_tile_changed(lv_event_t *e)
{
    (void)e;
    lv_obj_t *t = lv_tileview_get_tile_active(s_tv);
    int page = t == s_tile_maze ? 1 : t == s_tile_power ? 2 : 0;
    static const char *const names[N_TILES] = {"status", "maze", "power"};
    ESP_LOGI(TAG, "page: %s", names[page]);
    set_dots(page);
    game_maze_set_active(page == 1);
    ui_energy_set_active(page == 2);
}

static int clamp_pct(float x)
{
    return x < 0 ? 0 : x > 100 ? 100 : (int)(x + 0.5f);
}

static void build(lv_obj_t *scr, const lv_font_t *clock_font)
{
    // Transparent: the screen paints the background. An opaque tile adds a
    // full-screen fill to every frame of a swipe, when no tile covers it.
    lv_obj_set_style_bg_opa(scr, LV_OPA_TRANSP, 0);
    lv_obj_remove_flag(scr, LV_OBJ_FLAG_SCROLLABLE);

    // Header: device name (tap to rename) left, status chips right.
    lv_obj_t *head = lv_obj_create(scr);
    lv_obj_remove_style_all(head);
    lv_obj_remove_flag(head, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_size(head, LV_SIZE_CONTENT, LV_SIZE_CONTENT);
    lv_obj_set_flex_flow(head, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(head, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_END, LV_FLEX_ALIGN_END);
    lv_obj_set_style_pad_column(head, 14, 0);
    lv_obj_set_style_pad_hor(head, 8, 0);
    lv_obj_set_style_pad_ver(head, 2, 0);
    lv_obj_set_style_radius(head, 10, 0);
    lv_obj_set_style_bg_opa(head, LV_OPA_COVER, LV_STATE_PRESSED);
    lv_obj_set_pos(head, PAD - 8, PAD - 8);
    lv_obj_t *title = label(head, &lv_font_montserrat_36, C_TEXT, devname_active());
    lv_label_set_long_mode(title, LV_LABEL_LONG_DOT);
    lv_obj_set_style_max_width(title, 540, 0);
    label(head, &lv_font_montserrat_28, C_MUTED, LV_SYMBOL_EDIT);
    lv_obj_t *sub = label(head, &lv_font_montserrat_20, C_MUTED, "ESP32-P4 + ESP32-C6");
    lv_obj_set_style_pad_bottom(sub, 4, 0);
    make_tappable(head, on_rename);

    lv_obj_t *chips = lv_obj_create(scr);
    lv_obj_remove_style_all(chips);
    lv_obj_remove_flag(chips, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_size(chips, LV_SIZE_CONTENT, LV_SIZE_CONTENT);
    lv_obj_set_flex_flow(chips, LV_FLEX_FLOW_ROW);
    lv_obj_set_style_pad_column(chips, 36, 0);
    lv_obj_align(chips, LV_ALIGN_TOP_RIGHT, -PAD, PAD);
    w.wifi_chip = label(chips, &lv_font_montserrat_28, C_MUTED, LV_SYMBOL_WIFI " ...");
    w.batt_chip = label(chips, &lv_font_montserrat_28, C_MUTED, LV_SYMBOL_BATTERY_EMPTY " --");

    // Hero left: clock, date, time source.
    lv_obj_t *hero = column(scr, 4);
    lv_obj_set_pos(hero, PAD - 4, HERO_Y);
    lv_obj_t *clock_row = lv_obj_create(hero);
    lv_obj_remove_style_all(clock_row);
    lv_obj_set_size(clock_row, LV_SIZE_CONTENT, LV_SIZE_CONTENT);
    lv_obj_set_flex_flow(clock_row, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(clock_row, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_END, LV_FLEX_ALIGN_END);
    w.clock = label(clock_row, clock_font, C_TEXT, "--:--");
    w.seconds = label(clock_row, &lv_font_montserrat_48, C_MUTED, "");
    lv_obj_set_style_pad_bottom(w.seconds, CLOCK_PX / 5, 0); // sit near the digit baseline
    lv_obj_set_style_pad_left(w.seconds, 6, 0);
    w.date = label(hero, &lv_font_montserrat_36, C_TEXT, "");
    lv_obj_set_style_pad_left(w.date, 6, 0);
    w.sync = label(hero, &lv_font_montserrat_20, C_MUTED, "");
    lv_obj_set_style_pad_left(w.sync, 8, 0);
    lv_obj_set_style_pad_top(w.sync, 6, 0);

    // Hero right: Wi-Fi.
    lv_obj_t *c = card(scr, SCR_W - PAD - WIFI_W, HERO_Y, WIFI_W, HERO_H, "WI-FI  |  TAP TO CHANGE");
    w.wifi_ip = label(c, &lv_font_montserrat_48, C_MUTED, "Connecting...");
    w.wifi_line = label(c, &lv_font_montserrat_28, C_TEXT, "");
    lv_obj_t *rssi_row = lv_obj_create(c);
    lv_obj_remove_style_all(rssi_row);
    lv_obj_set_size(rssi_row, LV_PCT(100), LV_SIZE_CONTENT);
    lv_obj_set_flex_flow(rssi_row, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(rssi_row, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_set_style_pad_column(rssi_row, 16, 0);
    w.wifi_bar = bar(rssi_row, 260);
    w.wifi_rssi = label(rssi_row, &lv_font_montserrat_28, C_TEXT, "");
    w.wifi_gw = label(c, &lv_font_montserrat_20, C_MUTED, "");
    make_tappable(c, on_wifi_card);

    // Bottom row.
    int x = PAD;
    c = card(scr, x, ROW_Y, CARD_W, ROW_H, "BATTERY");
    w.batt_v = label(c, &lv_font_montserrat_48, C_TEXT, "--");
    w.batt_bar = bar(c, CARD_W - 44);
    w.batt_state = label(c, &lv_font_montserrat_28, C_MUTED, "");
    w.batt_note = label(c, &lv_font_montserrat_20, C_MUTED, "");
    lv_label_set_long_mode(w.batt_note, LV_LABEL_LONG_WRAP);
    lv_obj_set_width(w.batt_note, CARD_W - 44);

    x += CARD_W + GAP;
    c = card(scr, x, ROW_Y, CARD_W, ROW_H, "LAN ISOLATION");
    w.iso_big = label(c, &lv_font_montserrat_48, C_MUTED, "...");
    w.iso_line = label(c, &lv_font_montserrat_28, C_MUTED, "Waiting for Wi-Fi");
    lv_label_set_long_mode(w.iso_line, LV_LABEL_LONG_WRAP);
    lv_obj_set_width(w.iso_line, CARD_W - 44);
    lv_obj_t *iso_note = label(c, &lv_font_montserrat_20, C_MUTED, "Guest SSID with client isolation; probes the private LAN");
    lv_label_set_long_mode(iso_note, LV_LABEL_LONG_WRAP);
    lv_obj_set_width(iso_note, CARD_W - 44);

    x += CARD_W + GAP;
    c = card(scr, x, ROW_Y, CARD_W, ROW_H, "SYSTEM  |  FIRMWARE");
    w.sys_up = label(c, &lv_font_montserrat_36, C_TEXT, "");
    w.sys_heap = label(c, &lv_font_montserrat_20, C_MUTED, "");
    w.sys_chip = label(c, &lv_font_montserrat_20, C_MUTED, "");
    w.sys_sd = label(c, &lv_font_montserrat_20, C_MUTED, "");
    char idf[48];
    snprintf(idf, sizeof(idf), "IDF %s", esp_app_get_description()->idf_ver);
    label(c, &lv_font_montserrat_20, C_MUTED, idf);
    make_tappable(c, on_system_card);

    x += CARD_W + GAP;
    c = card(scr, x, ROW_Y, CARD_W, ROW_H, "TAILNET");
    w.ts_big = label(c, &lv_font_montserrat_36, C_MUTED, "Off");
    w.ts_ip = label(c, &lv_font_montserrat_28, C_TEXT, "");
    w.ts_peers = label(c, &lv_font_montserrat_20, C_MUTED, "");
    lv_obj_set_style_text_line_space(w.ts_peers, 6, 0);
    w.ts_echo = label(c, &lv_font_montserrat_20, C_MUTED, "");
    make_tappable(c, on_tailnet_card);
}

static void refresh_time(const app_status_t *st)
{
    char buf[64];
    time_t now = time(NULL);
    struct tm lt;
    localtime_r(&now, &lt);
    if (lt.tm_year + 1900 < 2025) {
        set_text(w.clock, "--:--");
        set_text(w.seconds, "");
        set_text(w.date, "Time not set");
    } else {
        strftime(buf, sizeof(buf), "%H:%M", &lt);
        set_text(w.clock, buf);
        strftime(buf, sizeof(buf), ":%S", &lt);
        set_text(w.seconds, buf);
        char day[16], mon[16];
        strftime(day, sizeof(day), "%A", &lt);
        strftime(mon, sizeof(mon), "%B", &lt);
        snprintf(buf, sizeof(buf), "%s, %s %d, %d", day, mon, lt.tm_mday, lt.tm_year + 1900);
        set_text(w.date, buf);
    }

    char zone[8];
    strftime(zone, sizeof(zone), "%Z", &lt);
    if (st->ntp_synced) {
        struct tm sl;
        localtime_r(&st->last_ntp, &sl);
        snprintf(buf, sizeof(buf), "%s  |  NTP synced %02d:%02d  |  RTC %s", zone, sl.tm_hour, sl.tm_min,
                 st->rtc_ok ? "updated" : "missing");
    } else if (st->rtc_restored) {
        snprintf(buf, sizeof(buf), "%s  |  from RTC, waiting for NTP", zone);
    } else {
        snprintf(buf, sizeof(buf), "%s  |  waiting for NTP", zone);
    }
    set_text(w.sync, buf);
}

static void refresh_wifi(const app_status_t *st)
{
    char buf[64];
    if (!st->wifi_up) {
        set_text(w.wifi_ip, "Not connected");
        set_color(w.wifi_ip, C_MUTED, LV_PART_MAIN);
        set_text(w.wifi_line, st->wifi_note[0] ? st->wifi_note : "Starting Wi-Fi");
        lv_bar_set_value(w.wifi_bar, 0, LV_ANIM_OFF);
        set_text(w.wifi_rssi, "");
        set_text(w.wifi_gw, "Tap to choose a network");
        set_text(w.wifi_chip, LV_SYMBOL_WIFI " offline");
        set_color(w.wifi_chip, C_RED, LV_PART_MAIN);
        return;
    }
    set_text(w.wifi_ip, st->ip);
    set_color(w.wifi_ip, C_TEXT, LV_PART_MAIN);
    snprintf(buf, sizeof(buf), "%s  |  ch %u  |  %s", st->ssid, st->channel, st->phy);
    set_text(w.wifi_line, buf);
    uint32_t col = st->rssi >= -60 ? C_GREEN : st->rssi >= -72 ? C_AMBER : C_RED;
    lv_bar_set_value(w.wifi_bar, clamp_pct((st->rssi + 90) * 100.0f / 60.0f), LV_ANIM_OFF);
    set_color(w.wifi_bar, col, LV_PART_INDICATOR);
    snprintf(buf, sizeof(buf), "%d dBm", st->rssi);
    set_text(w.wifi_rssi, buf);
    snprintf(buf, sizeof(buf), "Gateway %s  |  C6 firmware %s", st->gw, st->c6_fw[0] ? st->c6_fw : "?");
    set_text(w.wifi_gw, buf);
    snprintf(buf, sizeof(buf), LV_SYMBOL_WIFI " %s", st->ssid);
    set_text(w.wifi_chip, buf);
    set_color(w.wifi_chip, col, LV_PART_MAIN);
}

static void refresh_battery(void)
{
    char buf[64];
    float v, a;
    char stat;
    if (!power_get(&v, &a, &stat)) {
        return;
    }
    snprintf(buf, sizeof(buf), "%.2f V", v);
    set_text(w.batt_v, buf);
    uint32_t vcol = v > 7.4f ? C_GREEN : v > 6.8f ? C_AMBER : C_RED;
    lv_bar_set_value(w.batt_bar, clamp_pct((v - BATT_V_LO) * 100.0f / (BATT_V_HI - BATT_V_LO)), LV_ANIM_OFF);
    set_color(w.batt_bar, vcol, LV_PART_INDICATOR);

    // INA226 sign: positive = out of the pack.
    const char *sym;
    if (a < -0.02f) {
        snprintf(buf, sizeof(buf), "Charging %.0f mA", -a * 1e3f);
        set_color(w.batt_state, C_GREEN, LV_PART_MAIN);
        sym = LV_SYMBOL_CHARGE;
    } else if (a > 0.02f) {
        snprintf(buf, sizeof(buf), "On battery %.0f mA", a * 1e3f);
        set_color(w.batt_state, C_AMBER, LV_PART_MAIN);
        sym = v > 8.0f ? LV_SYMBOL_BATTERY_FULL : v > 7.6f ? LV_SYMBOL_BATTERY_3 : v > 7.2f ? LV_SYMBOL_BATTERY_2
              : v > 6.8f ? LV_SYMBOL_BATTERY_1 : LV_SYMBOL_BATTERY_EMPTY;
    } else {
        snprintf(buf, sizeof(buf), "Idle, on USB");
        set_color(w.batt_state, C_MUTED, LV_PART_MAIN);
        sym = LV_SYMBOL_USB;
    }
    set_text(w.batt_state, buf);
    snprintf(buf, sizeof(buf), "Charger enabled, CHG_STAT %c. Restarts below 8.0 V once full.", stat);
    set_text(w.batt_note, buf);

    snprintf(buf, sizeof(buf), "%s %.2f V", sym, v);
    set_text(w.batt_chip, buf);
    set_color(w.batt_chip, vcol, LV_PART_MAIN);
}

static void refresh_isolation(const app_status_t *st)
{
    char buf[64];
    switch (st->iso) {
    case ISO_NOT_RUN:
        set_text(w.iso_big, "...");
        set_text(w.iso_line, st->wifi_up ? "Probing" : "Waiting for Wi-Fi");
        break;
    case ISO_PASS:
        set_text(w.iso_big, "PASS");
        set_color(w.iso_big, C_GREEN, LV_PART_MAIN);
        snprintf(buf, sizeof(buf), "%d of %d LAN hosts blocked", st->iso_blocked, st->iso_total);
        set_text(w.iso_line, buf);
        set_color(w.iso_line, C_TEXT, LV_PART_MAIN);
        break;
    case ISO_NA:
        set_text(w.iso_big, "N/A");
        set_color(w.iso_big, C_MUTED, LV_PART_MAIN);
        set_text(w.iso_line, "Not on the home network");
        set_color(w.iso_line, C_MUTED, LV_PART_MAIN);
        break;
    case ISO_FAIL:
        set_text(w.iso_big, "FAIL");
        set_color(w.iso_big, C_RED, LV_PART_MAIN);
        snprintf(buf, sizeof(buf), "%d of %d LAN hosts reachable", st->iso_total - st->iso_blocked, st->iso_total);
        set_text(w.iso_line, buf);
        set_color(w.iso_line, C_RED, LV_PART_MAIN);
        break;
    }
}

static void refresh_system(const app_status_t *st)
{
    char buf[96]; // chip line (48) + C6 version (16) + text
    int64_t s = esp_timer_get_time() / 1000000;
    if (s < 3600) {
        snprintf(buf, sizeof(buf), "Up %dm %02ds", (int)(s / 60), (int)(s % 60));
    } else if (s < 86400) {
        snprintf(buf, sizeof(buf), "Up %dh %02dm", (int)(s / 3600), (int)(s / 60 % 60));
    } else {
        snprintf(buf, sizeof(buf), "Up %dd %dh", (int)(s / 86400), (int)(s / 3600 % 24));
    }
    set_text(w.sys_up, buf);
    snprintf(buf, sizeof(buf), "Free: %u KB internal, %.1f MB PSRAM",
             (unsigned)(heap_caps_get_free_size(MALLOC_CAP_INTERNAL) / 1024),
             heap_caps_get_free_size(MALLOC_CAP_SPIRAM) / 1048576.0);
    set_text(w.sys_heap, buf);
    snprintf(buf, sizeof(buf), "%s  |  C6 %s", s_chip_line, st->c6_fw[0] ? st->c6_fw : "?");
    set_text(w.sys_chip, buf);

    sdcard_info_t sd;
    sdcard_get(&sd);
    uint32_t col = C_MUTED;
    if (!sd.mounted) {
        snprintf(buf, sizeof(buf), "No SD card");
    } else if (sd.error) {
        snprintf(buf, sizeof(buf), "SD card error (removed?)");
        col = C_AMBER;
    } else {
        snprintf(buf, sizeof(buf), "SD card %.1f GB free", sd.free / 1e9);
    }
    set_text(w.sys_sd, buf);
    set_color(w.sys_sd, col, LV_PART_MAIN);
}

static void refresh_tailnet(const app_status_t *st)
{
    char buf[160];
    const char *state = st->ts_state[0] ? st->ts_state : "Off";
    set_text(w.ts_big, state);
    uint32_t col = st->ts_connected ? C_GREEN
                   : (strcmp(state, "Auth failed") == 0 || strcmp(state, "Error") == 0) ? C_RED
                   : (strcmp(state, "Off") == 0 || strcmp(state, TAILNET_STATE_NEEDS_KEY) == 0) ? C_MUTED
                   : C_AMBER;
    set_color(w.ts_big, col, LV_PART_MAIN);
    set_text(w.ts_ip, st->ts_ip);

    // Up to three peers: name, then direct / relay / offline.
    size_t off = 0;
    buf[0] = '\0';
    for (int i = 0; i < 3 && st->ts_peers[i].name[0]; i++) {
        const char *path = !st->ts_peers[i].online ? "offline" : st->ts_peers[i].direct ? "direct" : "relay";
        off += snprintf(buf + off, sizeof(buf) - off, "%s%s  %s", i ? "\n" : "", st->ts_peers[i].name, path);
        if (off >= sizeof(buf)) {
            break;
        }
    }
    if (st->ts_connected && !buf[0]) {
        snprintf(buf, sizeof(buf), "No peers visible");
    } else if (!st->ts_connected && !tailnet_enabled()) {
        snprintf(buf, sizeof(buf), "Switched off.\nTap to turn on.");
    }
    set_text(w.ts_peers, buf);
    if (st->ts_connected) {
        snprintf(buf, sizeof(buf), "UDP echo :9000  |  %lu served", (unsigned long)st->ts_echo_count);
    } else {
        buf[0] = '\0';
    }
    set_text(w.ts_echo, buf);
}

static void tick(lv_timer_t *t)
{
    (void)t;
    app_status_t st;
    status_get(&st);
    refresh_time(&st);
    refresh_wifi(&st);
    refresh_battery();
    refresh_isolation(&st);
    refresh_system(&st);
    refresh_tailnet(&st);
    ui_energy_tick();
}

static void bench_lock(bool take)
{
    if (take) {
        bsp_display_lock(0);
    } else {
        bsp_display_unlock();
    }
}

// LVGL clock with 1 ms resolution. The port advances it in 5 ms steps from
// an esp_timer, so the 16 ms refresh and input timers ran every 20 ms.
static uint32_t tick_ms(void)
{
    return (uint32_t)(esp_timer_get_time() / 1000);
}

esp_err_t ui_start(void)
{
    esp_chip_info_t chip;
    esp_chip_info(&chip);
    snprintf(s_chip_line, sizeof(s_chip_line), "ESP32-P4 v%d.%d", chip.revision / 100, chip.revision % 100);

    // Panel bring-up as in bsp_display_start_with_config(), but with our own
    // LVGL display (disp_pipe.c) instead of the port's, and our own touch
    // input (touch.c). The ST7121 is a TDDI part: its touch controller only
    // answers once LCD_RST is released (BSP_FEATURE_LCD). bsp_touch_new() then
    // powers it, and its firmware version tells the panel variants apart.
    ESP_ERROR_CHECK(bsp_feature_enable(BSP_FEATURE_LCD, true));
    esp_lcd_touch_handle_t tp = NULL;
    if (bsp_touch_new(NULL, &tp) != ESP_OK) {
        ESP_LOGW(TAG, "touch controller init failed");
    }
    bsp_display_config_t dcfg = {
        .dsi_bus = {.phy_clk_src = 0, .lane_bit_rate_mbps = BSP_LCD_MIPI_DSI_LANE_BITRATE_MBPS},
    };
    if (touch_fw_version() == 1) {
        dcfg.dsi_bus.lane_bit_rate_mbps = 965; // ST7121 panel (BSP_LCD_ST712X_MIPI_DSI_LANE_BITRATE_MBPS)
    }
    esp_lcd_panel_handle_t panel = NULL;
    esp_lcd_panel_io_handle_t io = NULL;
    if (bsp_display_new(&dcfg, &panel, &io) != ESP_OK) {
        ESP_LOGE(TAG, "display start failed");
        return ESP_FAIL;
    }
    esp_lcd_panel_disp_on_off(panel, true);
    lvgl_port_cfg_t port_cfg = ESP_LVGL_PORT_INIT_CONFIG();
    port_cfg.task_stack = 12 * 1024; // TinyTTF
    ESP_ERROR_CHECK(lvgl_port_init(&port_cfg));
    lv_display_t *disp = disp_pipe_create(panel);

    bsp_display_lock(0);
    lv_tick_set_cb(tick_ms);
    // 60 Hz refresh for the maze; idle frames cost nothing (no dirty areas).
    lv_timer_set_period(lv_display_get_refr_timer(disp), 16);
    // Interrupt-driven touch with its own reader task (touch.c). Older GT911
    // panels (INT not wired) go through the port, which polls them.
    lv_indev_t *touch = touch_start(disp);
    if (!touch && tp) {
        const lvgl_port_touch_cfg_t tcfg = {.disp = disp, .handle = tp};
        touch = lvgl_port_add_touch(&tcfg);
    }
    perf_start(disp, touch);
    lv_font_t *clock_font = lv_tiny_ttf_create_data(s_ttf_start, s_ttf_end - s_ttf_start, CLOCK_PX);
    if (!clock_font) {
        ESP_LOGW(TAG, "TinyTTF font failed, using Montserrat 48");
    }

    lv_obj_t *scr = lv_screen_active();
    lv_obj_set_style_bg_color(scr, lv_color_hex(C_BG), 0);
    lv_obj_set_style_bg_opa(scr, LV_OPA_COVER, 0);
    s_tv = lv_tileview_create(scr);
    lv_obj_set_size(s_tv, SCR_W, SCR_H);
    lv_obj_set_style_bg_opa(s_tv, LV_OPA_TRANSP, 0);
    lv_obj_set_scrollbar_mode(s_tv, LV_SCROLLBAR_MODE_OFF);
    lv_obj_t *tile_status = lv_tileview_add_tile(s_tv, 0, 0, LV_DIR_RIGHT);
    s_tile_maze = lv_tileview_add_tile(s_tv, 1, 0, LV_DIR_HOR);
    s_tile_power = lv_tileview_add_tile(s_tv, 2, 0, LV_DIR_LEFT);
    build(tile_status, clock_font ? clock_font : &lv_font_montserrat_48);
    game_maze_create(s_tile_maze);
    ui_energy_create(s_tile_power, clock_font ? clock_font : &lv_font_montserrat_48);
    build_dots(scr);
    lv_obj_add_event_cb(s_tv, on_tile_changed, LV_EVENT_VALUE_CHANGED, NULL);
    tick(NULL);
    lv_timer_create(tick, 1000, NULL);
    ESP_LOGI(TAG, "screen %dx%d", (int)lv_display_get_horizontal_resolution(disp),
             (int)lv_display_get_vertical_resolution(disp));
    bench_start(disp, s_tv, bench_lock);
    bsp_display_unlock();

    bsp_display_brightness_set(60);
    return ESP_OK;
}
