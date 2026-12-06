#include "ui_wifi.h"

#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include "esp_log.h"
#include "lvgl.h"

#include "ui_priv.h"
#include "wifi_sta.h"
#include "wifi_store.h"

static const char *TAG = "ui_wifi";

#define PAD 24
#define BODY_Y 108 // below the header
#define BODY_H (UI_SCR_H - BODY_Y)
#define TA_W 720
#define KB_H 360
#define MAX_ROWS (WIFI_SCAN_MAX + WIFI_STORE_MAX)

typedef enum { VIEW_LIST, VIEW_FORM, VIEW_BUSY } view_t;

typedef struct {
    char ssid[33];
    int8_t rssi;
    bool secured;
    bool in_range; // false: saved but not seen in the last scan
} row_t;

// All LVGL objects below are only touched from the LVGL task.
static struct {
    lv_obj_t *root, *status, *rescan;
    lv_obj_t *list_view, *list;
    lv_obj_t *form, *form_title, *form_note, *ta, *eye, *kb, *connect, *forget;
    lv_obj_t *busy, *spinner, *busy_msg, *busy_btns;
    lv_timer_t *timer;
    view_t view;
    uint32_t scan_seq;
    bool scanned_once, list_dirty;
    row_t rows[MAX_ROWS];
    int nrows;
    row_t sel; // network the form/busy views are about
    int close_in; // timer ticks until auto-close after success
} pk;

static uint32_t rssi_color(int rssi)
{
    return rssi >= -60 ? C_GREEN : rssi >= -72 ? C_AMBER : C_RED;
}

static void show(view_t v)
{
    pk.view = v;
    ui_set_hidden(pk.list_view, v != VIEW_LIST);
    ui_set_hidden(pk.form, v != VIEW_FORM);
    ui_set_hidden(pk.busy, v != VIEW_BUSY);
    ui_set_hidden(pk.rescan, v != VIEW_LIST);
    ui_set_hidden(pk.status, v != VIEW_LIST);
}

// --- Close ---

static void close_picker(void)
{
    if (!pk.root) {
        return;
    }
    if (pk.ta) {
        lv_textarea_set_text(pk.ta, ""); // don't leave the password in memory
    }
    if (pk.timer) {
        lv_timer_delete(pk.timer);
    }
    lv_obj_delete_async(pk.root);
    memset(&pk, 0, sizeof(pk));
}

static void on_close(lv_event_t *e)
{
    (void)e;
    close_picker();
}

// --- List view ---

static void rebuild_rows(const wifi_scan_entry_t *scan, int n)
{
    pk.nrows = 0;
    for (int i = 0; i < n && pk.nrows < MAX_ROWS; i++) {
        row_t *r = &pk.rows[pk.nrows++];
        strlcpy(r->ssid, scan[i].ssid, sizeof(r->ssid));
        r->rssi = scan[i].rssi;
        r->secured = scan[i].secured;
        r->in_range = true;
    }
    // Saved networks not in range, so they can still be forgotten.
    int saved = wifi_store_count();
    for (int i = 0; i < saved && pk.nrows < MAX_ROWS; i++) {
        wifi_cred_t c;
        if (!wifi_store_get(i, &c)) {
            continue;
        }
        bool seen = false;
        for (int j = 0; j < n && !seen; j++) {
            seen = strcmp(scan[j].ssid, c.ssid) == 0;
        }
        if (!seen) {
            row_t *r = &pk.rows[pk.nrows++];
            strlcpy(r->ssid, c.ssid, sizeof(r->ssid));
            r->rssi = 0;
            r->secured = c.pass[0] != '\0';
            r->in_range = false;
        }
        memset(&c, 0, sizeof(c));
    }
}

static void open_form(const row_t *r);

static void on_row(lv_event_t *e)
{
    int i = (int)(intptr_t)lv_event_get_user_data(e);
    if (i < 0 || i >= pk.nrows) {
        return;
    }
    char cur[33];
    if (wifi_sta_current_ssid(cur, sizeof(cur)) && strcmp(cur, pk.rows[i].ssid) == 0) {
        lv_label_set_text_fmt(pk.status, "Already connected to %s", cur);
        return;
    }
    open_form(&pk.rows[i]);
}

static void rebuild_list(void)
{
    lv_obj_clean(pk.list);
    char cur[33];
    bool connected = wifi_sta_current_ssid(cur, sizeof(cur));
    for (int i = 0; i < pk.nrows; i++) {
        const row_t *r = &pk.rows[i];
        bool is_cur = connected && strcmp(r->ssid, cur) == 0;
        bool saved = wifi_store_find(r->ssid, NULL);

        lv_obj_t *row = lv_button_create(pk.list);
        lv_obj_set_width(row, LV_PCT(100));
        lv_obj_set_height(row, LV_SIZE_CONTENT);
        lv_obj_set_style_bg_color(row, lv_color_hex(C_CARD), 0);
        lv_obj_set_style_bg_opa(row, LV_OPA_COVER, 0);
        lv_obj_set_style_bg_color(row, lv_color_hex(C_RAISED), LV_STATE_PRESSED);
        lv_obj_set_style_border_color(row, lv_color_hex(is_cur ? C_GREEN : C_BORDER), 0);
        lv_obj_set_style_border_width(row, is_cur ? 2 : 1, 0);
        lv_obj_set_style_radius(row, 14, 0);
        lv_obj_set_style_shadow_width(row, 0, 0);
        lv_obj_set_style_pad_hor(row, 24, 0);
        lv_obj_set_style_pad_ver(row, 18, 0);
        lv_obj_set_flex_flow(row, LV_FLEX_FLOW_ROW);
        lv_obj_set_flex_align(row, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
        lv_obj_set_style_pad_column(row, 20, 0);

        ui_label(row, &lv_font_montserrat_28, r->in_range ? rssi_color(r->rssi) : C_MUTED, LV_SYMBOL_WIFI);
        lv_obj_t *name = ui_label(row, &lv_font_montserrat_28, C_TEXT, r->ssid);
        lv_obj_set_flex_grow(name, 1);
        lv_label_set_long_mode(name, LV_LABEL_LONG_DOT);

        char detail[48];
        const char *kind = is_cur ? "Connected" : saved ? "Saved" : r->secured ? "Secured" : "Open";
        if (r->in_range) {
            snprintf(detail, sizeof(detail), "%s  |  %d dBm", kind, r->rssi);
        } else {
            snprintf(detail, sizeof(detail), "Saved  |  not in range");
        }
        ui_label(row, &lv_font_montserrat_20, is_cur ? C_GREEN : C_MUTED, detail);
        lv_obj_add_event_cb(row, on_row, LV_EVENT_CLICKED, (void *)(intptr_t)i);
    }
    if (!pk.nrows && pk.scanned_once) {
        ui_label(pk.list, &lv_font_montserrat_28, C_MUTED, "No networks found. Tap Rescan.");
    }
    pk.list_dirty = false;
}

static void on_rescan(lv_event_t *e)
{
    (void)e;
    wifi_sta_request_scan();
}

// --- Form view (password / connect / forget) ---

static void back_to_list(void)
{
    lv_textarea_set_text(pk.ta, "");
    show(VIEW_LIST);
    if (pk.list_dirty) {
        rebuild_list();
    }
}

static void on_cancel(lv_event_t *e)
{
    (void)e;
    back_to_list();
}

static void on_eye(lv_event_t *e)
{
    (void)e;
    bool hidden = lv_textarea_get_password_mode(pk.ta);
    lv_textarea_set_password_mode(pk.ta, !hidden);
    lv_label_set_text(lv_obj_get_child(pk.eye, 0), hidden ? LV_SYMBOL_EYE_CLOSE : LV_SYMBOL_EYE_OPEN);
}

static void form_note(uint32_t color, const char *text)
{
    lv_obj_set_style_text_color(pk.form_note, lv_color_hex(color), 0);
    lv_label_set_text(pk.form_note, text);
}

static void open_form(const row_t *r)
{
    pk.sel = *r;
    bool saved = wifi_store_find(r->ssid, NULL);
    bool need_pw = r->secured && !saved;
    lv_label_set_text(pk.form_title, r->ssid);
    lv_textarea_set_text(pk.ta, "");
    lv_textarea_set_password_mode(pk.ta, true);
    lv_label_set_text(lv_obj_get_child(pk.eye, 0), LV_SYMBOL_EYE_OPEN);
    ui_set_hidden(pk.ta, !need_pw);
    ui_set_hidden(pk.eye, !need_pw);
    ui_set_hidden(pk.kb, !need_pw);
    ui_set_hidden(pk.forget, !saved);
    if (need_pw) {
        lv_obj_add_state(pk.ta, LV_STATE_FOCUSED); // show the cursor
        form_note(C_MUTED, "Enter the password (8 to 63 characters).");
    } else if (saved) {
        form_note(C_MUTED, r->in_range ? "Saved network. Connect, or forget its saved password."
                                       : "Saved network, not seen in the last scan.");
    } else {
        form_note(C_AMBER, "Open network: no password, and traffic on the air is not encrypted "
                           "(tailnet traffic stays encrypted end to end).");
    }
    show(VIEW_FORM);
}

static void do_connect(void)
{
    bool saved = wifi_store_find(pk.sel.ssid, NULL);
    const char *pass = NULL; // NULL = use the saved password
    if (!saved) {
        if (pk.sel.secured) {
            pass = lv_textarea_get_text(pk.ta);
            size_t len = strlen(pass);
            if (len < 8 || len > 63) {
                form_note(C_RED, "The password must be 8 to 63 characters.");
                return;
            }
        } else {
            pass = "";
        }
    }
    wifi_sta_request_select(pk.sel.ssid, pass); // copies the password
    lv_textarea_set_text(pk.ta, "");
    pk.close_in = 0;
    lv_label_set_text_fmt(pk.busy_msg, "Connecting to %s...", pk.sel.ssid);
    lv_obj_set_style_text_color(pk.busy_msg, lv_color_hex(C_TEXT), 0);
    ui_set_hidden(pk.spinner, false);
    ui_set_hidden(pk.busy_btns, true);
    show(VIEW_BUSY);
}

static void on_connect(lv_event_t *e)
{
    (void)e;
    do_connect();
}

static void on_kb(lv_event_t *e)
{
    lv_event_code_t code = lv_event_get_code(e);
    if (code == LV_EVENT_READY) {
        do_connect();
    } else if (code == LV_EVENT_CANCEL) {
        back_to_list();
    }
}

static void on_forget(lv_event_t *e)
{
    (void)e;
    wifi_store_forget(pk.sel.ssid);
    ESP_LOGI(TAG, "forgot \"%s\"", pk.sel.ssid);
    // Out-of-range saved rows disappear; in-range ones lose their "Saved" tag.
    wifi_scan_entry_t scan[WIFI_SCAN_MAX];
    int n = wifi_sta_get_scan(scan, WIFI_SCAN_MAX, NULL, NULL);
    rebuild_rows(scan, n);
    pk.list_dirty = true;
    back_to_list();
}

static void on_retry(lv_event_t *e)
{
    (void)e;
    open_form(&pk.sel);
}

static void on_back(lv_event_t *e)
{
    (void)e;
    pk.list_dirty = true; // "Connected" marker may have moved
    back_to_list();
}

// --- Build ---

static void build(void)
{
    pk.root = ui_overlay();

    // Header
    lv_obj_t *title = ui_label(pk.root, &lv_font_montserrat_36, C_TEXT, LV_SYMBOL_WIFI "  Wi-Fi networks");
    lv_obj_set_pos(title, PAD, 18);
    pk.status = ui_label(pk.root, &lv_font_montserrat_20, C_MUTED, "Scanning...");
    lv_obj_set_pos(pk.status, PAD + 4, 66);
    lv_obj_t *hdr = ui_row_box(pk.root, 16);
    lv_obj_align(hdr, LV_ALIGN_TOP_RIGHT, -PAD, 16);
    pk.rescan = ui_button(hdr, LV_SYMBOL_REFRESH "  Rescan", C_CARD, on_rescan);
    ui_button(hdr, LV_SYMBOL_CLOSE "  Close", C_CARD, on_close);

    // List view
    pk.list_view = ui_box(pk.root);
    lv_obj_set_pos(pk.list_view, 0, BODY_Y);
    lv_obj_set_size(pk.list_view, UI_SCR_W, BODY_H);
    pk.list = lv_obj_create(pk.list_view);
    lv_obj_remove_style_all(pk.list);
    lv_obj_set_pos(pk.list, PAD, 0);
    lv_obj_set_size(pk.list, UI_SCR_W - 2 * PAD, BODY_H - 64);
    lv_obj_set_flex_flow(pk.list, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_style_pad_row(pk.list, 10, 0);
    lv_obj_set_scroll_dir(pk.list, LV_DIR_VER);
    lv_obj_t *warn = ui_label(pk.list_view, &lv_font_montserrat_20, C_MUTED,
                              "The Wi-Fi co-processor runs unverified firmware and holds the password of the "
                              "network it joins: prefer guest networks.");
    lv_obj_set_width(warn, UI_SCR_W - 2 * PAD);
    lv_label_set_long_mode(warn, LV_LABEL_LONG_WRAP);
    lv_obj_align(warn, LV_ALIGN_BOTTOM_LEFT, PAD, -18);

    // Form view
    pk.form = ui_box(pk.root);
    lv_obj_set_pos(pk.form, 0, BODY_Y - 8);
    lv_obj_set_size(pk.form, UI_SCR_W, BODY_H + 8);
    pk.form_title = ui_label(pk.form, &lv_font_montserrat_48, C_TEXT, "");
    lv_obj_set_pos(pk.form_title, PAD, 0);
    lv_obj_set_width(pk.form_title, UI_SCR_W - 2 * PAD);
    lv_label_set_long_mode(pk.form_title, LV_LABEL_LONG_DOT);
    pk.form_note = ui_label(pk.form, &lv_font_montserrat_20, C_MUTED, "");
    lv_obj_set_pos(pk.form_note, PAD + 2, 64);
    lv_obj_set_width(pk.form_note, UI_SCR_W - 2 * PAD);
    lv_label_set_long_mode(pk.form_note, LV_LABEL_LONG_WRAP);
    pk.ta = lv_textarea_create(pk.form);
    ui_style_textarea(pk.ta);
    lv_obj_set_pos(pk.ta, PAD, 112);
    lv_obj_set_size(pk.ta, TA_W, LV_SIZE_CONTENT);
    lv_textarea_set_one_line(pk.ta, true);
    lv_textarea_set_password_mode(pk.ta, true);
    lv_textarea_set_max_length(pk.ta, 63);
    lv_textarea_set_placeholder_text(pk.ta, "Password");
    pk.eye = ui_button(pk.form, LV_SYMBOL_EYE_OPEN, C_CARD, on_eye);
    lv_obj_align_to(pk.eye, pk.ta, LV_ALIGN_OUT_RIGHT_MID, 16, 0);
    lv_obj_t *btns = ui_row_box(pk.form, 16);
    lv_obj_align(btns, LV_ALIGN_TOP_RIGHT, -PAD, 112);
    pk.connect = ui_button(btns, LV_SYMBOL_OK "  Connect", C_BTN_PRIMARY, on_connect);
    pk.forget = ui_button(btns, LV_SYMBOL_TRASH "  Forget", C_BTN_DANGER, on_forget);
    ui_button(btns, "Cancel", C_CARD, on_cancel);
    pk.kb = lv_keyboard_create(pk.form);
    ui_style_keyboard(pk.kb);
    lv_obj_set_size(pk.kb, UI_SCR_W, KB_H);
    lv_obj_align(pk.kb, LV_ALIGN_BOTTOM_MID, 0, 0);
    lv_keyboard_set_textarea(pk.kb, pk.ta);
    lv_obj_add_event_cb(pk.kb, on_kb, LV_EVENT_READY, NULL);
    lv_obj_add_event_cb(pk.kb, on_kb, LV_EVENT_CANCEL, NULL);

    // Busy / result view
    pk.busy = ui_box(pk.root);
    lv_obj_set_pos(pk.busy, 0, BODY_Y);
    lv_obj_set_size(pk.busy, UI_SCR_W, BODY_H);
    pk.spinner = lv_spinner_create(pk.busy);
    lv_obj_set_size(pk.spinner, 96, 96);
    lv_obj_align(pk.spinner, LV_ALIGN_CENTER, 0, -110);
    lv_obj_set_style_arc_color(pk.spinner, lv_color_hex(C_BORDER), LV_PART_MAIN);
    lv_obj_set_style_arc_color(pk.spinner, lv_color_hex(C_BLUE), LV_PART_INDICATOR);
    lv_obj_set_style_arc_width(pk.spinner, 8, LV_PART_MAIN);
    lv_obj_set_style_arc_width(pk.spinner, 8, LV_PART_INDICATOR);
    pk.busy_msg = ui_label(pk.busy, &lv_font_montserrat_28, C_TEXT, "");
    lv_obj_set_width(pk.busy_msg, UI_SCR_W - 4 * PAD);
    lv_label_set_long_mode(pk.busy_msg, LV_LABEL_LONG_WRAP);
    lv_obj_set_style_text_align(pk.busy_msg, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_align(pk.busy_msg, LV_ALIGN_CENTER, 0, 0);
    pk.busy_btns = ui_row_box(pk.busy, 16);
    lv_obj_align(pk.busy_btns, LV_ALIGN_CENTER, 0, 110);
    ui_button(pk.busy_btns, "Try again", C_BTN_PRIMARY, on_retry);
    ui_button(pk.busy_btns, LV_SYMBOL_LEFT "  Back to list", C_CARD, on_back);
}

// --- Timer: scan results and connect progress (200 ms) ---

static void tick(lv_timer_t *t)
{
    (void)t;
    wifi_scan_entry_t scan[WIFI_SCAN_MAX];
    uint32_t seq;
    bool busy;
    int n = wifi_sta_get_scan(scan, WIFI_SCAN_MAX, &seq, &busy);
    if (seq != pk.scan_seq) {
        pk.scan_seq = seq;
        pk.scanned_once = true;
        rebuild_rows(scan, n);
        pk.list_dirty = true;
    }
    if (pk.view == VIEW_LIST && pk.list_dirty) {
        rebuild_list();
    }
    if (pk.view == VIEW_LIST) {
        if (busy) {
            lv_label_set_text(pk.status, "Scanning...");
        } else if (pk.scanned_once && strncmp(lv_label_get_text(pk.status), "Already", 7) != 0) {
            lv_label_set_text_fmt(pk.status, "%d network%s in range", n, n == 1 ? "" : "s");
        }
        if (busy) {
            lv_obj_add_state(pk.rescan, LV_STATE_DISABLED);
        } else {
            lv_obj_remove_state(pk.rescan, LV_STATE_DISABLED);
        }
    }

    if (pk.view == VIEW_BUSY && !pk.close_in) {
        char msg[96];
        switch (wifi_sta_get_select(msg, sizeof(msg))) {
        case WIFI_SELECT_OK:
            ui_set_hidden(pk.spinner, true);
            lv_label_set_text(pk.busy_msg, msg);
            lv_obj_set_style_text_color(pk.busy_msg, lv_color_hex(C_GREEN), 0);
            pk.close_in = 8; // 1.6 s, then back to the status screen
            break;
        case WIFI_SELECT_FAILED:
            if (lv_obj_has_flag(pk.busy_btns, LV_OBJ_FLAG_HIDDEN)) {
                ui_set_hidden(pk.spinner, true);
                lv_label_set_text(pk.busy_msg, msg);
                lv_obj_set_style_text_color(pk.busy_msg, lv_color_hex(C_RED), 0);
                ui_set_hidden(pk.busy_btns, false);
            }
            break;
        default:
            break;
        }
    }
    if (pk.close_in && --pk.close_in == 0) {
        close_picker();
    }
}

void ui_wifi_picker_open(void)
{
    if (pk.root) {
        return;
    }
    memset(&pk, 0, sizeof(pk));
    build();
    show(VIEW_LIST);
    // Show the last results at once (if any), then the fresh scan.
    wifi_scan_entry_t scan[WIFI_SCAN_MAX];
    int n = wifi_sta_get_scan(scan, WIFI_SCAN_MAX, &pk.scan_seq, NULL);
    pk.scanned_once = pk.scan_seq != 0;
    rebuild_rows(scan, n);
    rebuild_list();
    wifi_sta_request_scan();
    pk.timer = lv_timer_create(tick, 200, NULL);
    ESP_LOGI(TAG, "picker opened");
}
