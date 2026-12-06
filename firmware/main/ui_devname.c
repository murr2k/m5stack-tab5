// Device name editor. Saving restarts the device: the name is set on the
// Wi-Fi netif before DHCP and handed to MicroLink at start, so a restart is
// the one place it takes effect everywhere at once.
#include "ui_devname.h"

#include <string.h>
#include "devname.h"
#include "esp_log.h"
#include "esp_system.h"
#include "sdkconfig.h"
#include "ui_priv.h"

static const char *TAG = "ui_devname";

#define RESTART_DELAY_MS 1200

static struct {
    lv_obj_t *root, *ta, *kb, *msg, *buttons;
} ed;

static void close_editor(void)
{
    if (!ed.root) {
        return;
    }
    lv_obj_delete_async(ed.root);
    memset(&ed, 0, sizeof(ed));
}

static void show_msg(uint32_t color, const char *text)
{
    lv_obj_set_style_text_color(ed.msg, lv_color_hex(color), 0);
    lv_label_set_text(ed.msg, text);
}

static void do_restart(lv_timer_t *t)
{
    (void)t;
    ESP_LOGI(TAG, "restarting to apply the device name");
    esp_restart();
}

static void save(void)
{
    const char *name = lv_textarea_get_text(ed.ta);
    if (!devname_valid(name)) {
        show_msg(C_RED, "Use 1 to 32 letters, digits or hyphens,\nnot starting or ending with a hyphen.");
        return;
    }
    if (strcmp(name, devname_active()) == 0) {
        ESP_LOGI(TAG, "name unchanged");
        close_editor();
        return;
    }
    if (devname_save(name) != ESP_OK) {
        show_msg(C_RED, "Could not save the name.");
        return;
    }
    show_msg(C_GREEN, "Saved. Restarting...");
    lv_obj_add_state(ed.ta, LV_STATE_DISABLED);
    ui_set_hidden(ed.kb, true);
    ui_set_hidden(ed.buttons, true);
    lv_timer_t *t = lv_timer_create(do_restart, RESTART_DELAY_MS, NULL);
    lv_timer_set_repeat_count(t, 1);
}

static void on_save(lv_event_t *e)
{
    (void)e;
    save();
}

static void on_default(lv_event_t *e)
{
    (void)e;
    lv_textarea_set_text(ed.ta, CONFIG_APP_DEVICE_NAME);
    show_msg(C_MUTED, "");
}

static void on_cancel(lv_event_t *e)
{
    (void)e;
    close_editor();
}

static void on_kb(lv_event_t *e)
{
    lv_event_code_t code = lv_event_get_code(e);
    if (code == LV_EVENT_READY) {
        save();
    } else if (code == LV_EVENT_CANCEL) {
        close_editor();
    }
}

void ui_devname_open(void)
{
    if (ed.root) {
        return;
    }
    ed.root = ui_overlay();

    lv_obj_t *title = ui_label(ed.root, &lv_font_montserrat_36, C_TEXT, "Device name");
    lv_obj_set_pos(title, 40, 24);

    lv_obj_t *note = ui_label(ed.root, &lv_font_montserrat_20, C_MUTED,
                              "Network hostname (shown by your router) and tailnet name (Tailscale shows it in "
                              "lowercase). Letters, digits and hyphens, up to 32. Saving restarts the device.");
    lv_label_set_long_mode(note, LV_LABEL_LONG_WRAP);
    lv_obj_set_width(note, UI_SCR_W - 80);
    lv_obj_set_pos(note, 40, 80);

    ed.ta = lv_textarea_create(ed.root);
    ui_style_textarea(ed.ta);
    lv_textarea_set_one_line(ed.ta, true);
    lv_textarea_set_accepted_chars(ed.ta, DEVNAME_CHARS);
    lv_textarea_set_max_length(ed.ta, DEVNAME_MAX);
    lv_textarea_set_placeholder_text(ed.ta, CONFIG_APP_DEVICE_NAME);
    char cur[DEVNAME_MAX + 1];
    devname_get_saved(cur, sizeof(cur));
    lv_textarea_set_text(ed.ta, cur);
    lv_obj_set_width(ed.ta, 620);
    lv_obj_set_pos(ed.ta, 40, 156);
    lv_obj_add_state(ed.ta, LV_STATE_FOCUSED);

    ed.msg = ui_label(ed.root, &lv_font_montserrat_20, C_MUTED, "");
    lv_obj_set_pos(ed.msg, 690, 166);

    ed.buttons = ui_row_box(ed.root, 16);
    lv_obj_set_pos(ed.buttons, 40, 252);
    ui_button(ed.buttons, LV_SYMBOL_OK "  Save and restart", C_BTN_PRIMARY, on_save);
    ui_button(ed.buttons, "Default", C_RAISED, on_default);
    ui_button(ed.buttons, "Cancel", C_RAISED, on_cancel);

    ed.kb = lv_keyboard_create(ed.root);
    ui_style_keyboard(ed.kb);
    lv_obj_set_size(ed.kb, UI_SCR_W, 360);
    lv_obj_align(ed.kb, LV_ALIGN_BOTTOM_MID, 0, 0);
    lv_keyboard_set_mode(ed.kb, LV_KEYBOARD_MODE_TEXT_UPPER);
    lv_keyboard_set_textarea(ed.kb, ed.ta);
    lv_obj_add_event_cb(ed.kb, on_kb, LV_EVENT_READY, NULL);
    lv_obj_add_event_cb(ed.kb, on_kb, LV_EVENT_CANCEL, NULL);

    ESP_LOGI(TAG, "editor opened");
}
