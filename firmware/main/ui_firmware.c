#include "ui_firmware.h"

#include <ctype.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "esp_heap_caps.h"
#include "esp_log.h"
#include "fwupdate.h"
#include "ui_priv.h"

static const char *TAG = "ui_fw";

// Laid out like the Wi-Fi picker (ui_wifi.c): a header with Rescan and Close,
// a list of rows, a confirm view and a busy view. Rows grow to fit their
// description.
#define PAD 24
#define BODY_Y 108 // below the header
#define BODY_H (UI_SCR_H - BODY_Y)
#define NOTE_H 80 // footnote under the list
#define ROW_RUN (-1)
#define ROW_OTHER (-2)
#define HOLD_TICKS 15 // 3 s for a one-off status message

typedef enum { VIEW_LIST, VIEW_CONFIRM, VIEW_BUSY } view_t;

// All LVGL objects below are only touched from the LVGL task.
static struct {
    lv_obj_t *root, *status, *rescan, *close;
    lv_obj_t *list_view, *list;
    lv_obj_t *cf, *cf_title, *cf_note, *cf_go;
    lv_obj_t *busy, *spinner, *busy_msg, *bar, *busy_btns;
    lv_timer_t *timer;
    view_t view;
    fw_file_t *files; // PSRAM copy of the last scan, FW_MAX_FILES
    int n;
    fw_slot_t run, other;
    int sel; // file index, or ROW_OTHER
    uint32_t gen;
    fw_phase_t phase;
    int hold;
} p;

// Skips identical text: the timer refreshes these every 200 ms.
static void set_text(lv_obj_t *l, uint32_t color, const char *text)
{
    if (strcmp(lv_label_get_text(l), text) != 0) {
        lv_label_set_text(l, text);
    }
    lv_obj_set_style_text_color(l, lv_color_hex(color), 0);
}

static void set_enabled(lv_obj_t *o, bool on)
{
    if (on) {
        lv_obj_remove_state(o, LV_STATE_DISABLED);
    } else {
        lv_obj_add_state(o, LV_STATE_DISABLED);
    }
}

static void flash_status(uint32_t color, const char *text)
{
    set_text(p.status, color, text);
    p.hold = HOLD_TICKS;
}

static void show(view_t v)
{
    p.view = v;
    ui_set_hidden(p.list_view, v != VIEW_LIST);
    ui_set_hidden(p.cf, v != VIEW_CONFIRM);
    ui_set_hidden(p.busy, v != VIEW_BUSY);
    ui_set_hidden(p.rescan, v != VIEW_LIST);
    ui_set_hidden(p.status, v != VIEW_LIST);
    ui_set_hidden(p.close, v == VIEW_BUSY); // shown again if the job fails
}

static bool job_idle(void)
{
    return p.phase == FW_IDLE || p.phase == FW_FAILED;
}

// --- Close ---

static void close_panel(void)
{
    if (!p.root || (p.view == VIEW_BUSY && p.phase != FW_FAILED)) {
        return; // never mid-write, and not while the restart is pending
    }
    lv_timer_delete(p.timer);
    lv_obj_delete_async(p.root);
    heap_caps_free(p.files);
    memset(&p, 0, sizeof(p));
}

static void on_close(lv_event_t *e)
{
    (void)e;
    close_panel();
}

// --- List view ---

static void slot_desc(char *buf, size_t len, const fw_slot_t *s)
{
    if (s->present) {
        snprintf(buf, len, "%s  |  IDF %s  |  built %s %s", s->version, s->idf, s->date, s->time);
    } else {
        snprintf(buf, len, "Empty");
    }
}

static void capitalize(char *buf, size_t len, const char *s)
{
    snprintf(buf, len, "%s", s);
    buf[0] = (char)toupper((unsigned char)buf[0]);
}

static bool bad_state(const char *s)
{
    return strcmp(s, "rolled back") == 0 || strcmp(s, "invalid") == 0;
}

static void open_confirm(int sel);

static void on_row(lv_event_t *e)
{
    int i = (int)(intptr_t)lv_event_get_user_data(e);
    if (!job_idle()) {
        flash_status(C_AMBER, "Busy; try again in a moment");
        return;
    }
    char buf[112];
    if (i == ROW_RUN) {
        snprintf(buf, sizeof(buf), "Slot %c is the one running", p.run.label);
        flash_status(C_MUTED, buf);
    } else if (i == ROW_OTHER) {
        if (p.other.present) {
            open_confirm(ROW_OTHER);
        } else {
            snprintf(buf, sizeof(buf), "Slot %c is empty: install an image from the card", p.other.label);
            flash_status(C_MUTED, buf);
        }
    } else if (i >= 0 && i < p.n) {
        if (p.files[i].ok) {
            open_confirm(i);
        } else {
            flash_status(C_AMBER, p.files[i].why);
        }
    }
}

// Icon, then the name over a description that wraps, then an optional tag.
static lv_obj_t *add_row(int idx, const char *icon, uint32_t icon_col, const char *name, const char *desc,
                         uint32_t desc_col, const char *tag, uint32_t tag_col)
{
    lv_obj_t *row = lv_button_create(p.list);
    lv_obj_set_width(row, LV_PCT(100));
    lv_obj_set_height(row, LV_SIZE_CONTENT);
    lv_obj_set_style_bg_color(row, lv_color_hex(C_CARD), 0);
    lv_obj_set_style_bg_opa(row, LV_OPA_COVER, 0);
    lv_obj_set_style_bg_color(row, lv_color_hex(C_RAISED), LV_STATE_PRESSED);
    lv_obj_set_style_border_color(row, lv_color_hex(C_BORDER), 0);
    lv_obj_set_style_border_width(row, 1, 0);
    lv_obj_set_style_radius(row, 14, 0);
    lv_obj_set_style_shadow_width(row, 0, 0);
    lv_obj_set_style_pad_hor(row, 24, 0);
    lv_obj_set_style_pad_ver(row, 18, 0);
    lv_obj_set_flex_flow(row, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(row, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_set_style_pad_column(row, 20, 0);

    ui_label(row, &lv_font_montserrat_28, icon_col, icon);
    lv_obj_t *col = ui_box(row);
    lv_obj_remove_flag(col, LV_OBJ_FLAG_CLICKABLE); // taps go to the row
    lv_obj_set_height(col, LV_SIZE_CONTENT);
    lv_obj_set_flex_grow(col, 1);
    lv_obj_set_flex_flow(col, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_style_pad_row(col, 6, 0);
    lv_obj_t *nm = ui_label(col, &lv_font_montserrat_28, C_TEXT, name);
    lv_obj_set_width(nm, LV_PCT(100));
    lv_label_set_long_mode(nm, LV_LABEL_LONG_WRAP);
    lv_obj_t *ds = ui_label(col, &lv_font_montserrat_20, desc_col, desc);
    lv_obj_set_width(ds, LV_PCT(100));
    lv_label_set_long_mode(ds, LV_LABEL_LONG_WRAP);
    if (tag && tag[0]) {
        ui_label(row, &lv_font_montserrat_20, tag_col, tag);
    }
    lv_obj_add_event_cb(row, on_row, LV_EVENT_CLICKED, (void *)(intptr_t)idx);
    return row;
}

static void section(const char *text)
{
    lv_obj_t *l = ui_label(p.list, &lv_font_montserrat_20, C_MUTED, text);
    lv_obj_set_style_pad_top(l, 4, 0);
}

static void rebuild_list(void)
{
    lv_obj_clean(p.list);
    if (!p.gen) {
        return; // no scan yet: the status line says "Reading the card..."
    }
    char name[16], desc[200], tag[48];

    section("In flash");
    slot_desc(desc, sizeof(desc), &p.run);
    snprintf(name, sizeof(name), "Slot %c", p.run.label);
    snprintf(tag, sizeof(tag), "Running%s%s", p.run.state[0] ? ", " : "", p.run.state);
    lv_obj_t *r = add_row(ROW_RUN, LV_SYMBOL_DRIVE, C_GREEN, name, desc, C_MUTED, tag, C_GREEN);
    lv_obj_set_style_border_color(r, lv_color_hex(C_GREEN), 0);
    lv_obj_set_style_border_width(r, 2, 0);

    slot_desc(desc, sizeof(desc), &p.other);
    snprintf(name, sizeof(name), "Slot %c", p.other.label);
    capitalize(tag, sizeof(tag), p.other.present ? p.other.state : "");
    if (p.other.present && !p.other.picker) {
        size_t k = strlen(tag);
        snprintf(tag + k, sizeof(tag) - k, "%sNo picker", k ? ", " : "");
    }
    add_row(ROW_OTHER, LV_SYMBOL_DRIVE, C_MUTED, name, desc, C_MUTED, tag,
            bad_state(p.other.state) || (p.other.present && !p.other.picker) ? C_AMBER : C_MUTED);

    section("On the SD card");
    for (int i = 0; i < p.n; i++) {
        const fw_file_t *f = &p.files[i];
        double mb = f->size / 1048576.0;
        if (f->ok) {
            snprintf(desc, sizeof(desc), "%s  |  IDF %s  |  built %s %s  |  %.2f MB", f->version, f->idf, f->date,
                     f->time, mb);
        } else if (f->project[0]) {
            snprintf(desc, sizeof(desc), "%s  |  %s %s  |  %.2f MB", f->why, f->project, f->version, mb);
        } else {
            snprintf(desc, sizeof(desc), "%s  |  %.2f MB", f->why, mb);
        }
        const char *t = f->running ? "Running now" : !f->ok ? "Not installable" : !f->picker ? "No picker" : NULL;
        r = add_row(i, LV_SYMBOL_FILE, f->ok ? C_BLUE : C_MUTED, f->name, desc, f->ok ? C_MUTED : C_AMBER, t,
                    f->running ? C_GREEN : C_AMBER);
        if (!f->ok) {
            lv_obj_set_style_opa(r, LV_OPA_70, 0);
        }
    }
    if (!p.n) {
        ui_label(p.list, &lv_font_montserrat_28, C_MUTED, "No .bin files in the card's root or in " FW_DIR ".");
    }
    lv_obj_scroll_to_y(p.list, 0, LV_ANIM_OFF);
}

static void list_status(const fw_progress_t *pr)
{
    char buf[160];
    int k;
    if (pr->phase == FW_SCANNING) {
        set_text(p.status, C_MUTED, "Reading the card...");
        return;
    }
    if (pr->phase == FW_FAILED) { // the scan's: "No SD card"
        k = snprintf(buf, sizeof(buf), "%s", pr->msg);
    } else if (pr->phase != FW_IDLE) {
        return;
    } else if (p.n) {
        k = snprintf(buf, sizeof(buf), "%d image%s on the card: tap one to install it", p.n, p.n == 1 ? "" : "s");
    } else {
        k = snprintf(buf, sizeof(buf), "No images on the card");
    }
    if (p.other.present && k > 0 && k < (int)sizeof(buf)) {
        snprintf(buf + k, sizeof(buf) - k, "%s slot %c to restart into it", p.n ? ", or" : ". Tap", p.other.label);
    }
    set_text(p.status, pr->phase == FW_FAILED ? C_AMBER : C_MUTED, buf);
}

static void on_rescan(lv_event_t *e)
{
    (void)e;
    p.hold = 0;
    fw_scan_start();
}

// --- Confirm view ---

static const char TRIAL_NOTE[] = "It runs on trial and confirms itself 30 s after its screen is up. If it crashes "
                                 "first, the next restart returns to slot %c.";
// For an image without the picker marker (fw_desc_t): v0.1.0, or a build
// from before the marker. Said first, in amber: there is no way back on
// screen.
static const char NO_PICKER_NOTE[] = "No picker: this firmware cannot bring you back here. To come back, restart "
                                     "the Tab5 (double-click the power button, wait 5 s, click it once). It never "
                                     "confirms itself, so slot %c, %s, boots again.";

static void open_confirm(int sel)
{
    p.sel = sel;
    char title[80], note[640], go[48], what[200];
    size_t k;
    bool back = sel == ROW_OTHER ? p.other.picker : p.files[sel].picker;
    if (sel == ROW_OTHER) {
        snprintf(title, sizeof(title), "Slot %c", p.other.label);
        slot_desc(what, sizeof(what), &p.other);
        k = snprintf(note, sizeof(note), "%s\n\nRestarts into slot %c. ", what, p.other.label);
        snprintf(go, sizeof(go), LV_SYMBOL_REFRESH "  Restart into slot %c", p.other.label);
    } else {
        const fw_file_t *f = &p.files[sel];
        snprintf(title, sizeof(title), "%s", f->name);
        k = snprintf(note, sizeof(note), "%s  |  IDF %s  |  built %s %s  |  %.2f MB\n\nWrites slot %c", f->version,
                     f->idf, f->date, f->time, f->size / 1048576.0, p.other.label);
        if (k < sizeof(note) && p.other.present) {
            k += snprintf(note + k, sizeof(note) - k, " (replacing %s)", p.other.version);
        }
        if (k < sizeof(note)) {
            k += snprintf(note + k, sizeof(note) - k, " and restarts into it. ");
        }
        snprintf(go, sizeof(go), LV_SYMBOL_DOWNLOAD "  Install and restart");
    }
    if (k < sizeof(note)) {
        if (back) {
            snprintf(note + k, sizeof(note) - k, TRIAL_NOTE, p.run.label);
        } else {
            snprintf(note + k, sizeof(note) - k, NO_PICKER_NOTE, p.run.label, p.run.version);
        }
    }
    lv_label_set_text(p.cf_title, title);
    lv_label_set_text(p.cf_note, note);
    lv_obj_set_style_text_color(p.cf_note, lv_color_hex(back ? C_MUTED : C_AMBER), 0);
    lv_label_set_text(lv_obj_get_child(p.cf_go, 0), go);
    show(VIEW_CONFIRM);
}

static void busy_start(void)
{
    ui_set_hidden(p.spinner, false);
    ui_set_hidden(p.bar, true);
    ui_set_hidden(p.busy_btns, true);
    lv_bar_set_value(p.bar, 0, LV_ANIM_OFF);
    set_text(p.busy_msg, C_TEXT, "Starting...");
    show(VIEW_BUSY);
}

static void on_go(lv_event_t *e)
{
    (void)e;
    esp_err_t err;
    if (p.sel == ROW_OTHER) {
        ESP_LOGI(TAG, "restart into slot %c", p.other.label);
        err = fw_boot_other_start();
    } else if (p.sel >= 0 && p.sel < p.n) {
        ESP_LOGI(TAG, "install %s", p.files[p.sel].name);
        err = fw_install_start(p.files[p.sel].path);
    } else {
        return;
    }
    if (err != ESP_OK) {
        show(VIEW_LIST);
        flash_status(C_AMBER, "Busy; try again in a moment");
        return;
    }
    busy_start();
}

static void on_cancel(lv_event_t *e)
{
    (void)e;
    show(VIEW_LIST);
}

// --- Busy view ---

static void on_back(lv_event_t *e)
{
    (void)e;
    show(VIEW_LIST);
    fw_scan_start(); // a failed install may have left the other slot empty
}

static void busy_update(const fw_progress_t *pr, bool changed)
{
    char buf[112];
    switch (pr->phase) {
    case FW_WRITING:
        if (pr->total) {
            ui_set_hidden(p.bar, false);
            lv_bar_set_value(p.bar, (int32_t)((uint64_t)pr->done * 100 / pr->total), LV_ANIM_OFF);
            snprintf(buf, sizeof(buf), "Writing slot %c: %.1f of %.1f MB", p.other.label, pr->done / 1048576.0,
                     pr->total / 1048576.0);
        } else {
            snprintf(buf, sizeof(buf), "Preparing slot %c...", p.other.label);
        }
        set_text(p.busy_msg, C_TEXT, buf);
        break;
    case FW_SWITCHING:
        snprintf(buf, sizeof(buf), "Checking slot %c...", p.other.label);
        set_text(p.busy_msg, C_TEXT, buf);
        break;
    case FW_DONE:
        if (changed) {
            ui_set_hidden(p.spinner, true);
            if (pr->total) {
                lv_bar_set_value(p.bar, 100, LV_ANIM_OFF);
            }
            set_text(p.busy_msg, C_GREEN, pr->msg);
        }
        break;
    case FW_FAILED:
        if (changed) {
            ui_set_hidden(p.spinner, true);
            ui_set_hidden(p.bar, true);
            set_text(p.busy_msg, C_RED, pr->msg);
            ui_set_hidden(p.busy_btns, false);
            ui_set_hidden(p.close, false);
        }
        break;
    default:
        break;
    }
}

// --- Build ---

static void build(void)
{
    p.root = ui_overlay();

    // Header
    lv_obj_t *title = ui_label(p.root, &lv_font_montserrat_36, C_TEXT, LV_SYMBOL_DOWNLOAD "  Firmware");
    lv_obj_set_pos(title, PAD, 18);
    p.status = ui_label(p.root, &lv_font_montserrat_20, C_MUTED, "Reading the card...");
    lv_obj_set_pos(p.status, PAD + 4, 66);
    lv_obj_t *hdr = ui_row_box(p.root, 16);
    lv_obj_align(hdr, LV_ALIGN_TOP_RIGHT, -PAD, 16);
    p.rescan = ui_button(hdr, LV_SYMBOL_REFRESH "  Rescan", C_CARD, on_rescan);
    p.close = ui_button(hdr, LV_SYMBOL_CLOSE "  Close", C_CARD, on_close);

    // List view
    p.list_view = ui_box(p.root);
    lv_obj_set_pos(p.list_view, 0, BODY_Y);
    lv_obj_set_size(p.list_view, UI_SCR_W, BODY_H);
    p.list = lv_obj_create(p.list_view);
    lv_obj_remove_style_all(p.list);
    lv_obj_set_pos(p.list, PAD, 0);
    lv_obj_set_size(p.list, UI_SCR_W - 2 * PAD, BODY_H - NOTE_H);
    lv_obj_set_flex_flow(p.list, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_style_pad_row(p.list, 10, 0);
    lv_obj_set_scroll_dir(p.list, LV_DIR_VER);
    lv_obj_t *note = ui_label(p.list_view, &lv_font_montserrat_20, C_MUTED,
                              "Images come from " FW_DIR " and the card's root. A new image runs on trial and "
                              "confirms itself 30 s after its screen is up; one that crashes first, or cannot "
                              "confirm (v0.1.0 and older), runs only until the next restart.");
    lv_obj_set_width(note, UI_SCR_W - 2 * PAD);
    lv_label_set_long_mode(note, LV_LABEL_LONG_WRAP);
    lv_obj_align(note, LV_ALIGN_BOTTOM_LEFT, PAD, -18);

    // Confirm view
    p.cf = ui_box(p.root);
    lv_obj_set_pos(p.cf, 0, BODY_Y - 8);
    lv_obj_set_size(p.cf, UI_SCR_W, BODY_H + 8);
    lv_obj_set_flex_flow(p.cf, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_style_pad_hor(p.cf, PAD, 0);
    lv_obj_set_style_pad_row(p.cf, 24, 0);
    p.cf_title = ui_label(p.cf, &lv_font_montserrat_48, C_TEXT, "");
    lv_obj_set_width(p.cf_title, LV_PCT(100));
    lv_label_set_long_mode(p.cf_title, LV_LABEL_LONG_WRAP);
    p.cf_note = ui_label(p.cf, &lv_font_montserrat_28, C_MUTED, "");
    lv_obj_set_width(p.cf_note, LV_PCT(100));
    lv_label_set_long_mode(p.cf_note, LV_LABEL_LONG_WRAP);
    lv_obj_t *btns = ui_row_box(p.cf, 16);
    p.cf_go = ui_button(btns, "", C_BTN_PRIMARY, on_go);
    ui_button(btns, "Cancel", C_CARD, on_cancel);

    // Busy / result view
    p.busy = ui_box(p.root);
    lv_obj_set_pos(p.busy, 0, BODY_Y);
    lv_obj_set_size(p.busy, UI_SCR_W, BODY_H);
    p.spinner = lv_spinner_create(p.busy);
    lv_obj_set_size(p.spinner, 96, 96);
    lv_obj_align(p.spinner, LV_ALIGN_CENTER, 0, -110);
    lv_obj_set_style_arc_color(p.spinner, lv_color_hex(C_BORDER), LV_PART_MAIN);
    lv_obj_set_style_arc_color(p.spinner, lv_color_hex(C_BLUE), LV_PART_INDICATOR);
    lv_obj_set_style_arc_width(p.spinner, 8, LV_PART_MAIN);
    lv_obj_set_style_arc_width(p.spinner, 8, LV_PART_INDICATOR);
    p.busy_msg = ui_label(p.busy, &lv_font_montserrat_28, C_TEXT, "");
    lv_obj_set_width(p.busy_msg, UI_SCR_W - 4 * PAD);
    lv_label_set_long_mode(p.busy_msg, LV_LABEL_LONG_WRAP);
    lv_obj_set_style_text_align(p.busy_msg, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_align(p.busy_msg, LV_ALIGN_CENTER, 0, 0);
    p.bar = lv_bar_create(p.busy);
    lv_obj_set_size(p.bar, 720, 14);
    lv_obj_align(p.bar, LV_ALIGN_CENTER, 0, 70);
    lv_bar_set_range(p.bar, 0, 100);
    lv_obj_set_style_bg_color(p.bar, lv_color_hex(C_RAISED), LV_PART_MAIN);
    lv_obj_set_style_bg_opa(p.bar, LV_OPA_COVER, LV_PART_MAIN);
    lv_obj_set_style_bg_color(p.bar, lv_color_hex(C_BLUE), LV_PART_INDICATOR);
    p.busy_btns = ui_row_box(p.busy, 16);
    lv_obj_align(p.busy_btns, LV_ALIGN_CENTER, 0, 120);
    ui_button(p.busy_btns, LV_SYMBOL_LEFT "  Back to list", C_CARD, on_back);
}

// --- Timer: scan results and job progress (200 ms) ---

static void tick(lv_timer_t *t)
{
    (void)t;
    fw_progress_t pr;
    fw_progress(&pr);
    // Not while confirming: p.sel indexes p.files.
    if (pr.scan_gen != p.gen && p.view != VIEW_CONFIRM) {
        p.gen = pr.scan_gen;
        fw_slots(&p.run, &p.other);
        p.n = fw_files(p.files, FW_MAX_FILES);
        rebuild_list();
    }
    bool changed = pr.phase != p.phase;
    p.phase = pr.phase;
    if (p.hold > 0) {
        p.hold--;
    }
    if (p.view == VIEW_LIST) {
        if (!p.hold) {
            list_status(&pr);
        }
        set_enabled(p.rescan, job_idle());
    } else if (p.view == VIEW_BUSY) {
        busy_update(&pr, changed);
    }
}

void ui_firmware_open(void)
{
    if (p.root) {
        return;
    }
    memset(&p, 0, sizeof(p));
    p.files = heap_caps_calloc(FW_MAX_FILES, sizeof(fw_file_t), MALLOC_CAP_SPIRAM);
    if (!p.files) {
        ESP_LOGE(TAG, "out of memory");
        return;
    }
    build();
    show(VIEW_LIST);
    p.phase = (fw_phase_t)-1; // first tick sets everything
    // Show the last scan at once (if any), then a fresh one.
    fw_progress_t pr;
    fw_progress(&pr);
    if (pr.scan_gen) {
        p.gen = pr.scan_gen;
        fw_slots(&p.run, &p.other);
        p.n = fw_files(p.files, FW_MAX_FILES);
    }
    rebuild_list();
    if (fw_scan_start() != ESP_OK) {
        ESP_LOGW(TAG, "a firmware job is already running");
    }
    p.timer = lv_timer_create(tick, 200, NULL);
    tick(NULL);
    ESP_LOGI(TAG, "panel opened");
}
