#include "ui_energy.h"

#include <math.h>
#include <stdio.h>
#include <string.h>
#include <time.h>

#include "energy.h"
#include "ui_priv.h"

_Static_assert(ENERGY_GAP == LV_CHART_POINT_NONE, "chart gap marker");

// Grid shared with the status tile (ui.c).
#define PAD 24
#define GAP 16
#define HERO_Y 72
#define HERO_H 280
#define CARD_X 584
#define CARD_W ((UI_SCR_W - PAD - CARD_X - GAP) / 2)
#define ROW_Y (HERO_Y + HERO_H + GAP)
#define ROW_H (UI_SCR_H - PAD - ROW_Y)

// Chart card interior.
#define PLOT_W (UI_SCR_W - 2 * PAD - 44)
#define CHART_X 64
#define CHART_Y 10
#define CHART_W (PLOT_W - CHART_X)
#define CHART_H 196
#define YTICKS 5 // grid lines, bottom (0) to top

#define C_GRID C_RAISED
#define C_PEAK 0x2F5A88 // dim C_BLUE

static struct {
    lv_obj_t *fresh;
    lv_obj_t *now_num, *now_unit, *now_avg, *now_range;
    lv_obj_t *day_kwh, *day_cost, *day_rate, *day_reads;
    lv_obj_t *bp_cost, *bp_bar, *bp_line, *bp_proj, *bp_dates;
    lv_obj_t *chart, *ylab[YTICKS];
    lv_chart_series_t *s_peak, *s_mean;
} w;

// The chart's series point straight into this copy.
static energy_data_t s_d;
static uint32_t s_seq, s_series_seq;

static void set_text(lv_obj_t *l, const char *text)
{
    if (strcmp(lv_label_get_text(l), text) != 0) {
        lv_label_set_text(l, text);
    }
}

static void set_color(lv_obj_t *l, uint32_t color)
{
    lv_color_t c = lv_color_hex(color);
    if (!lv_color_eq(lv_obj_get_style_text_color(l, LV_PART_MAIN), c)) {
        lv_obj_set_style_text_color(l, c, LV_PART_MAIN);
    }
}

static lv_obj_t *card(lv_obj_t *parent, int x, int y, int wd, int h, const char *title)
{
    lv_obj_t *c = ui_box(parent);
    lv_obj_set_pos(c, x, y);
    lv_obj_set_size(c, wd, h);
    lv_obj_set_style_bg_color(c, lv_color_hex(C_CARD), 0);
    lv_obj_set_style_bg_opa(c, LV_OPA_COVER, 0);
    lv_obj_set_style_radius(c, 16, 0);
    lv_obj_set_style_border_color(c, lv_color_hex(C_BORDER), 0);
    lv_obj_set_style_border_width(c, 1, 0);
    lv_obj_set_style_pad_all(c, 22, 0);
    lv_obj_set_flex_flow(c, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_style_pad_row(c, 10, 0);
    lv_obj_t *t = ui_label(c, &lv_font_montserrat_20, C_MUTED, title);
    lv_obj_set_style_text_letter_space(t, 2, 0);
    lv_obj_set_style_pad_bottom(t, 6, 0);
    return c;
}

// "677 W", "1.09 kW", "12.3 kW"; "--" when unknown.
static void fmt_power(char *out, size_t n, float watts)
{
    if (isnan(watts)) {
        snprintf(out, n, "--");
    } else if (watts < 1000) {
        snprintf(out, n, "%d W", (int)lroundf(watts));
    } else {
        snprintf(out, n, watts < 10000 ? "%.2f kW" : "%.1f kW", watts / 1000);
    }
}

// Axis label: "0", "750 W", "2 kW", "2.5 kW".
static void fmt_axis(char *out, size_t n, int32_t watts)
{
    if (watts == 0) {
        snprintf(out, n, "0");
    } else if (watts < 1000) {
        snprintf(out, n, "%d W", (int)watts);
    } else if (watts % 1000 == 0) {
        snprintf(out, n, "%d kW", (int)(watts / 1000));
    } else {
        snprintf(out, n, "%.1f kW", watts / 1000.0f);
    }
}

static void fmt_money(char *out, size_t n, const char *prefix, float v)
{
    if (isnan(v)) {
        snprintf(out, n, "%s--", prefix);
    } else {
        snprintf(out, n, "%s$%.2f", prefix, v);
    }
}

static void fmt_day(char *out, size_t n, int32_t day)
{
    time_t t = (time_t)day * 86400;
    struct tm tm;
    gmtime_r(&t, &tm);
    char mon[8];
    strftime(mon, sizeof mon, "%b", &tm);
    snprintf(out, n, "%s %d", mon, tm.tm_mday);
}

// Grid step for YTICKS-1 intervals covering max_w: 1, 2, 2.5 or 5 x 10^k.
static int32_t axis_step(int32_t max_w)
{
    float raw = max_w / (float)(YTICKS - 1);
    if (raw < 25) {
        raw = 25;
    }
    float mag = powf(10, floorf(log10f(raw)));
    float r = raw / mag;
    float s = r <= 1 ? 1 : r <= 2 ? 2 : r <= 2.5f ? 2.5f : r <= 5 ? 5 : 10;
    return (int32_t)lroundf(s * mag);
}

static void refresh_chart(void)
{
    int32_t top = 0;
    for (int i = 0; i < ENERGY_PTS; i++) {
        if (s_d.max_w[i] != ENERGY_GAP && s_d.max_w[i] > top) {
            top = s_d.max_w[i];
        }
    }
    int32_t step = axis_step(top ? top : 1000);
    lv_chart_set_axis_range(w.chart, LV_CHART_AXIS_PRIMARY_Y, 0, step * (YTICKS - 1));
    for (int k = 0; k < YTICKS; k++) {
        char t[16];
        fmt_axis(t, sizeof t, step * k);
        set_text(w.ylab[k], t);
    }
    lv_chart_refresh(w.chart);
}

static void refresh_values(void)
{
    char t[64];
    const energy_data_t *d = &s_d;

    // Hero: the number and its unit apart, so the unit can sit smaller.
    fmt_power(t, sizeof t, d->power_w);
    char *sp = strchr(t, ' ');
    if (sp) {
        *sp = '\0';
    }
    set_text(w.now_num, t);
    set_text(w.now_unit, sp ? sp + 1 : "");
    char a[24], b[24];
    fmt_power(a, sizeof a, d->avg_24h_w);
    snprintf(t, sizeof t, "24 h average %s", a);
    set_text(w.now_avg, t);
    fmt_power(a, sizeof a, d->min_24h_w);
    fmt_power(b, sizeof b, d->max_24h_w);
    snprintf(t, sizeof t, "low %s, peak %s", a, b);
    set_text(w.now_range, t);

    // 24 h: energy from the average draw.
    if (isnan(d->avg_24h_w)) {
        set_text(w.day_kwh, "-- kWh");
    } else {
        snprintf(t, sizeof t, "%.1f kWh", d->avg_24h_w * 24 / 1000);
        set_text(w.day_kwh, t);
    }
    fmt_money(t, sizeof t, "", d->cost_24h);
    set_text(w.day_cost, t);
    if (isnan(d->rate_kwh)) {
        set_text(w.day_rate, "at the Tier 1 rate");
    } else {
        snprintf(t, sizeof t, "at $%.4f/kWh", d->rate_kwh);
        set_text(w.day_rate, t);
    }
    snprintf(t, sizeof t, "%d of %d readings", d->reads_rx, d->reads_exp);
    set_text(w.day_reads, d->reads_exp > 0 ? t : "");

    // Billing period.
    fmt_money(t, sizeof t, "", d->bp_cost);
    set_text(w.bp_cost, t);
    if (d->bp_days > 0) {
        lv_bar_set_range(w.bp_bar, 0, d->bp_days);
        lv_bar_set_value(w.bp_bar, d->bp_day, LV_ANIM_OFF);
    }
    snprintf(t, sizeof t, "day %d of %d, %.0f kWh", d->bp_day, d->bp_days, d->bp_kwh);
    set_text(w.bp_line, t);
    if (isnan(d->bp_projected)) {
        set_text(w.bp_proj, "");
    } else {
        snprintf(t, sizeof t, "projected $%.0f", d->bp_projected);
        set_text(w.bp_proj, t);
    }
    if (d->bp_first >= 0 && d->bp_last >= d->bp_first) {
        fmt_day(a, sizeof a, d->bp_first);
        fmt_day(b, sizeof b, d->bp_last);
        snprintf(t, sizeof t, "%s to %s", a, b);
        set_text(w.bp_dates, t);
    }
}

// Header chip: how old the latest meter reading is, or what went wrong.
static void refresh_fresh(void)
{
    char t[96];
    uint32_t color = C_MUTED;
    time_t now = time(NULL);
    long age = (s_d.reading_time && now >= APP_BUILD_EPOCH) ? (long)(now - s_d.reading_time) : -1;
    if (!s_d.have_stats) {
        snprintf(t, sizeof t, "%s", s_d.err[0] ? s_d.err : "Loading...");
        color = s_d.err[0] ? C_RED : C_MUTED;
    } else {
        char ago[24];
        if (age < 0) {
            snprintf(ago, sizeof ago, "updated");
        } else if (age < 60) {
            snprintf(ago, sizeof ago, "%ld s ago", age);
        } else if (age < 3600) {
            snprintf(ago, sizeof ago, "%ld min ago", age / 60);
        } else {
            snprintf(ago, sizeof ago, "%ld h ago", age / 3600);
        }
        color = age < 0 ? C_MUTED : age <= 90 ? C_GREEN : age <= 600 ? C_AMBER : C_RED;
        if (s_d.err[0]) {
            snprintf(t, sizeof t, LV_SYMBOL_WARNING " %s, %s", ago, s_d.err);
            if (color == C_GREEN) {
                color = C_AMBER;
            }
        } else {
            snprintf(t, sizeof t, LV_SYMBOL_CHARGE " %s", ago);
        }
    }
    set_text(w.fresh, t);
    set_color(w.fresh, color);
}

void ui_energy_tick(void)
{
    if (energy_get(&s_d, &s_seq)) {
        if (s_d.have_stats) {
            refresh_values();
        }
        if (s_d.series_seq != s_series_seq) {
            s_series_seq = s_d.series_seq;
            refresh_chart();
        }
    }
    refresh_fresh();
}

void ui_energy_set_active(bool on)
{
    energy_set_active(on);
    if (on) {
        ui_energy_tick();
    }
}

static lv_obj_t *legend_item(lv_obj_t *row, uint32_t color, const char *text)
{
    lv_obj_t *it = ui_row_box(row, 8);
    lv_obj_set_flex_align(it, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_t *sw = ui_box(it);
    lv_obj_set_size(sw, 22, 4);
    lv_obj_set_style_bg_color(sw, lv_color_hex(color), 0);
    lv_obj_set_style_bg_opa(sw, LV_OPA_COVER, 0);
    ui_label(it, &lv_font_montserrat_20, C_MUTED, text);
    return it;
}

static void build_chart(lv_obj_t *tile)
{
    lv_obj_t *c = card(tile, PAD, ROW_Y, UI_SCR_W - 2 * PAD, ROW_H, "LAST 24 HOURS");
    lv_obj_t *legend = ui_row_box(c, 24);
    lv_obj_set_ignore_layout(legend, true);
    lv_obj_align(legend, LV_ALIGN_TOP_RIGHT, 0, 0);
    legend_item(legend, C_BLUE, "average");
    legend_item(legend, C_PEAK, "peak");

    lv_obj_t *plot = ui_box(c);
    lv_obj_set_size(plot, PLOT_W, CHART_Y + CHART_H + 36);

    lv_obj_t *ch = lv_chart_create(plot);
    w.chart = ch;
    // Not a touch target: swipes over the chart move the tileview.
    lv_obj_set_clickable(ch, false);
    lv_obj_set_scrollable(ch, false);
    lv_obj_set_pos(ch, CHART_X, CHART_Y);
    lv_obj_set_size(ch, CHART_W, CHART_H);
    lv_obj_set_style_bg_opa(ch, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(ch, 0, 0);
    lv_obj_set_style_radius(ch, 0, 0);
    lv_obj_set_style_pad_all(ch, 0, 0);
    lv_obj_set_style_line_color(ch, lv_color_hex(C_GRID), LV_PART_MAIN);
    lv_obj_set_style_line_width(ch, 1, LV_PART_MAIN);
    lv_obj_set_style_line_width(ch, 2, LV_PART_ITEMS);
    lv_obj_set_style_size(ch, 0, 0, LV_PART_INDICATOR); // no point markers
    lv_chart_set_type(ch, LV_CHART_TYPE_LINE);
    lv_chart_set_point_count(ch, ENERGY_PTS);
    lv_chart_set_div_line_count(ch, YTICKS, 5);
    lv_chart_set_axis_range(ch, LV_CHART_AXIS_PRIMARY_Y, 0, 1000);
    for (int i = 0; i < ENERGY_PTS; i++) {
        s_d.mean_w[i] = s_d.max_w[i] = ENERGY_GAP;
    }
    // Peak first, so the average draws on top of it.
    w.s_peak = lv_chart_add_series(ch, lv_color_hex(C_PEAK), LV_CHART_AXIS_PRIMARY_Y);
    w.s_mean = lv_chart_add_series(ch, lv_color_hex(C_BLUE), LV_CHART_AXIS_PRIMARY_Y);
    lv_chart_set_series_ext_y_array(ch, w.s_peak, s_d.max_w);
    lv_chart_set_series_ext_y_array(ch, w.s_mean, s_d.mean_w);

    // Y labels, right-aligned left of the grid lines (k = 0 at the bottom).
    for (int k = 0; k < YTICKS; k++) {
        lv_obj_t *l = ui_label(plot, &lv_font_montserrat_20, C_MUTED, "");
        lv_obj_set_width(l, CHART_X - 10);
        lv_obj_set_style_text_align(l, LV_TEXT_ALIGN_RIGHT, 0);
        lv_obj_set_pos(l, 0, CHART_Y + CHART_H - CHART_H * k / (YTICKS - 1) - 11);
        w.ylab[k] = l;
    }
    // X labels under the vertical grid lines.
    static const char *const xs[] = {"-24 h", "-18 h", "-12 h", "-6 h", "now"};
    for (int k = 0; k < 5; k++) {
        lv_obj_t *l = ui_label(plot, &lv_font_montserrat_20, C_MUTED, xs[k]);
        lv_obj_set_width(l, 100);
        int x = CHART_X + CHART_W * k / 4;
        lv_text_align_t al = k == 0 ? LV_TEXT_ALIGN_LEFT : k == 4 ? LV_TEXT_ALIGN_RIGHT : LV_TEXT_ALIGN_CENTER;
        lv_obj_set_style_text_align(l, al, 0);
        lv_obj_set_pos(l, k == 0 ? x : k == 4 ? x - 100 : x - 50, CHART_Y + CHART_H + 10);
    }
}

void ui_energy_create(lv_obj_t *tile, const lv_font_t *big)
{
    lv_obj_set_style_bg_opa(tile, LV_OPA_TRANSP, 0);
    lv_obj_set_scrollable(tile, false);

    // Header: title left, data freshness right.
    lv_obj_t *head = ui_row_box(tile, 14);
    lv_obj_set_flex_align(head, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_END, LV_FLEX_ALIGN_END);
    lv_obj_set_pos(head, PAD, PAD - 6);
    ui_label(head, &lv_font_montserrat_36, C_TEXT, "Home power");
    lv_obj_t *sub = ui_label(head, &lv_font_montserrat_20, C_MUTED, "linknode.com, Eagle-200 meter feed");
    lv_obj_set_style_pad_bottom(sub, 4, 0);
    w.fresh = ui_label(tile, &lv_font_montserrat_28, C_MUTED, "");
    lv_obj_align(w.fresh, LV_ALIGN_TOP_RIGHT, -PAD, PAD - 2);

    // Hero: current draw.
    lv_obj_t *hero = ui_box(tile);
    lv_obj_set_size(hero, CARD_X - PAD - GAP, LV_SIZE_CONTENT);
    lv_obj_set_flex_flow(hero, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_style_pad_row(hero, 4, 0);
    lv_obj_set_pos(hero, PAD - 4, HERO_Y);
    lv_obj_t *num_row = ui_row_box(hero, 10);
    lv_obj_set_flex_align(num_row, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_END, LV_FLEX_ALIGN_END);
    w.now_num = ui_label(num_row, big, C_TEXT, "--");
    w.now_unit = ui_label(num_row, &lv_font_montserrat_48, C_MUTED, "W");
    lv_obj_set_style_pad_bottom(w.now_unit, lv_font_get_line_height(big) / 6, 0);
    w.now_avg = ui_label(hero, &lv_font_montserrat_36, C_TEXT, "");
    lv_obj_set_style_pad_left(w.now_avg, 6, 0);
    w.now_range = ui_label(hero, &lv_font_montserrat_20, C_MUTED, "");
    lv_obj_set_style_pad_left(w.now_range, 8, 0);
    lv_obj_set_style_pad_top(w.now_range, 6, 0);

    lv_obj_t *c = card(tile, CARD_X, HERO_Y, CARD_W, HERO_H, "24 H USAGE");
    w.day_kwh = ui_label(c, &lv_font_montserrat_48, C_TEXT, "");
    w.day_cost = ui_label(c, &lv_font_montserrat_36, C_TEXT, "");
    w.day_rate = ui_label(c, &lv_font_montserrat_20, C_MUTED, "");
    w.day_reads = ui_label(c, &lv_font_montserrat_20, C_MUTED, "");

    c = card(tile, CARD_X + CARD_W + GAP, HERO_Y, CARD_W, HERO_H, "THIS BILL SO FAR");
    w.bp_cost = ui_label(c, &lv_font_montserrat_48, C_TEXT, "");
    w.bp_bar = lv_bar_create(c);
    lv_obj_set_size(w.bp_bar, CARD_W - 44, 10);
    lv_obj_set_style_bg_color(w.bp_bar, lv_color_hex(C_BORDER), LV_PART_MAIN);
    lv_obj_set_style_bg_opa(w.bp_bar, LV_OPA_COVER, LV_PART_MAIN);
    lv_obj_set_style_bg_color(w.bp_bar, lv_color_hex(C_BLUE), LV_PART_INDICATOR);
    lv_obj_set_style_radius(w.bp_bar, 5, LV_PART_MAIN);
    lv_obj_set_style_radius(w.bp_bar, 5, LV_PART_INDICATOR);
    w.bp_line = ui_label(c, &lv_font_montserrat_20, C_MUTED, "");
    w.bp_proj = ui_label(c, &lv_font_montserrat_28, C_TEXT, "");
    w.bp_dates = ui_label(c, &lv_font_montserrat_20, C_MUTED, "");

    build_chart(tile);
    refresh_fresh();
}
