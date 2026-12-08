#include "ui_tailnet.h"

#include <stdio.h>
#include <string.h>

#include "esp_log.h"
#include "status.h"
#include "tailnet.h"
#include "ui_priv.h"

static const char *TAG = "ui_tailnet";

static struct {
    lv_obj_t *root, *sw, *state;
    lv_timer_t *timer;
} p;

static void close_panel(void)
{
    if (!p.root) {
        return;
    }
    lv_timer_delete(p.timer);
    lv_obj_delete_async(p.root);
    memset(&p, 0, sizeof(p));
}

static void refresh(lv_timer_t *t)
{
    (void)t;
    app_status_t st;
    status_get(&st);
    char buf[96];
    uint32_t col;
    if (st.ts_connected) {
        snprintf(buf, sizeof(buf), "Connected as %s, %d peer%s", st.ts_ip, st.ts_peer_count,
                 st.ts_peer_count == 1 ? "" : "s");
        col = C_GREEN;
    } else {
        const char *s = st.ts_state[0] ? st.ts_state : tailnet_enabled() ? "Waiting for the network" : "Off";
        snprintf(buf, sizeof(buf), "%s", s);
        col = strcmp(s, "Off") == 0 ? C_MUTED
              : (strcmp(s, TAILNET_STATE_NEEDS_KEY) == 0 || strcmp(s, "Init failed") == 0 ||
                 strcmp(s, "Auth failed") == 0 || strcmp(s, "Error") == 0) ? C_RED
              : C_AMBER;
    }
    if (strcmp(lv_label_get_text(p.state), buf) != 0) {
        lv_label_set_text(p.state, buf);
    }
    lv_obj_set_style_text_color(p.state, lv_color_hex(col), 0);
}

static void on_switch(lv_event_t *e)
{
    (void)e;
    tailnet_set_enabled(lv_obj_has_state(p.sw, LV_STATE_CHECKED));
    refresh(NULL);
}

static void on_done(lv_event_t *e)
{
    (void)e;
    close_panel();
}

void ui_tailnet_open(void)
{
    if (p.root) {
        return;
    }
    p.root = ui_overlay();

    lv_obj_t *title = ui_label(p.root, &lv_font_montserrat_36, C_TEXT, "Tailnet");
    lv_obj_set_pos(title, 40, 24);

    lv_obj_t *note = ui_label(p.root, &lv_font_montserrat_20, C_MUTED,
                              "MicroLink, a Tailscale-compatible client, keeps the Tab5 on your tailnet "
                              "(UDP echo on port 9000). Off disconnects it at once and keeps it off after "
                              "a restart; on rejoins under the device name.");
    lv_label_set_long_mode(note, LV_LABEL_LONG_WRAP);
    lv_obj_set_width(note, UI_SCR_W - 80);
    lv_obj_set_pos(note, 40, 80);

    lv_obj_t *row = ui_row_box(p.root, 32);
    lv_obj_set_flex_align(row, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_set_pos(row, 40, 170);
    ui_label(row, &lv_font_montserrat_28, C_TEXT, "Join the tailnet");
    p.sw = lv_switch_create(row);
    lv_obj_set_size(p.sw, 104, 52);
    lv_obj_set_style_bg_color(p.sw, lv_color_hex(C_BORDER), LV_PART_MAIN);
    lv_obj_set_style_bg_opa(p.sw, LV_OPA_COVER, LV_PART_MAIN);
    lv_obj_set_style_bg_color(p.sw, lv_color_hex(C_BTN_PRIMARY), LV_PART_INDICATOR | LV_STATE_CHECKED);
    lv_obj_set_style_bg_color(p.sw, lv_color_hex(C_TEXT), LV_PART_KNOB);
    lv_obj_set_style_opa(p.sw, LV_OPA_40, LV_STATE_DISABLED);
    if (tailnet_enabled()) {
        lv_obj_add_state(p.sw, LV_STATE_CHECKED);
    }
    if (!tailnet_available()) {
        lv_obj_add_state(p.sw, LV_STATE_DISABLED);
    }
    lv_obj_add_event_cb(p.sw, on_switch, LV_EVENT_VALUE_CHANGED, NULL);

    p.state = ui_label(p.root, &lv_font_montserrat_28, C_MUTED, "");
    lv_obj_set_pos(p.state, 40, 256);

    lv_obj_t *done = ui_button(p.root, LV_SYMBOL_OK "  Done", C_RAISED, on_done);
    lv_obj_set_pos(done, 40, 330);

    p.timer = lv_timer_create(refresh, 500, NULL);
    refresh(NULL);
    ESP_LOGI(TAG, "panel opened (switch %s)", tailnet_enabled() ? "on" : "off");
}
