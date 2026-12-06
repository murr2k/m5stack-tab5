// Tilt maze. The maze is drawn once per game into an RGB565 canvas (PSRAM);
// the ball is a small separate object, so a frame only redraws around it.
//
// Physics, in canvas pixels: tilt (accelerometer minus the reading taken at
// "zero tilt") accelerates the ball, rolling friction decays its speed, and
// it collides as a circle against the wall rectangles of the 3x3 cells around
// it. Each frame is split into sub-steps shorter than half the ball radius so
// the ball cannot pass through a wall.
#include "game_maze.h"

#include <math.h>
#include <stdio.h>
#include <string.h>
#include "esp_log.h"
#include "esp_random.h"
#include "esp_timer.h"
#include "imu.h"
#include "maze.h"
#include "ui_priv.h"

static const char *TAG = "maze";

// Layout (tile pixels).
#define HUD_H 64
#define DOTS_H 20 // left free at the bottom for the page dots
#define AREA_W UI_SCR_W
#define AREA_H (UI_SCR_H - HUD_H - DOTS_H)
#define MARGIN 6

// Accelerometer axis (0 = x, 1 = y, 2 = z) and sign whose reading is the
// specific force along screen-right and screen-down (landscape UI).
// Measured: flat and face up reads z = -1 g, so +z points into the screen;
// screen x/y run along sensor y/x. Right x down = into for both frames (both
// right-handed), which forces the two signs to differ; the remaining choice
// (a 180 degree turn about z) was checked by play on 2026-12-05.
#define AX_RIGHT 1
#define SG_RIGHT 1.0f
#define AX_DOWN 0
#define SG_DOWN -1.0f
#define LOG_ACCEL 0 // 1: log the accelerometer at 2 Hz while playing

// Feel.
#define GAIN 2600.0f    // px/s^2 per g of tilt
#define DEADZONE 0.012f // g
#define FRICTION 1.4f   // 1/s, speed decay from rolling resistance
#define VMAX 1400.0f    // px/s
#define RESTITUTION 0.35f
#define LPF 0.35f        // accelerometer low-pass weight per frame
#define DRAIN_PULL 70.0f // 1/s^2, pull toward the drain centre inside its rim
#define FRAME_MS 16

// Cell size per level; later levels keep the last one.
static const int CELL_BY_LEVEL[] = {80, 68, 58, 50, 44, 38};
#define N_LEVELS ((int)(sizeof(CELL_BY_LEVEL) / sizeof(CELL_BY_LEVEL[0])))

#define COL_FLOOR 0x10161E
#define COL_WALL 0x388BFD
#define COL_WALL_HI 0x79C0FF
#define COL_HOLE 0x010409
#define COL_START 0x30363D

typedef enum { G_READY, G_PLAYING, G_DROPPING, G_WON } gstate_t;

static struct {
    lv_obj_t *canvas, *ball, *shine, *hud_level, *hud_time, *win, *win_title, *win_text;
    lv_draw_buf_t *buf;
    lv_timer_t *timer;
    maze_t m;
    int level;
    int cell, wall, ox, oy;
    float r, drain_r;
    float px, py, vx, vy; // ball, canvas px
    float gx, gy;         // drain centre
    float ref[3], filt[3];
    bool need_zero, have_filt, active;
    gstate_t state;
    int64_t t_start, t_end, t_last, t_paused;
    int best_ds[N_LEVELS + 1]; // best time per level, deciseconds (0 = none)
    uint32_t frames;
} g;

// --- Canvas drawing (direct RGB565 writes) ---

static inline uint16_t rgb565(uint32_t hex)
{
    return lv_color_to_u16(lv_color_hex(hex));
}

static void fill_rect(int x0, int y0, int x1, int y1, uint16_t c)
{
    x0 = x0 < 0 ? 0 : x0;
    y0 = y0 < 0 ? 0 : y0;
    x1 = x1 > AREA_W ? AREA_W : x1;
    y1 = y1 > AREA_H ? AREA_H : y1;
    for (int y = y0; y < y1; y++) {
        uint16_t *row = (uint16_t *)(g.buf->data + (size_t)y * g.buf->header.stride);
        for (int x = x0; x < x1; x++) {
            row[x] = c;
        }
    }
}

static void fill_circle(float cx, float cy, float rad, uint16_t c)
{
    int y0 = (int)floorf(cy - rad), y1 = (int)ceilf(cy + rad);
    for (int y = y0 < 0 ? 0 : y0; y <= y1 && y < AREA_H; y++) {
        float dy = y + 0.5f - cy;
        float span = rad * rad - dy * dy;
        if (span < 0) {
            continue;
        }
        float half = sqrtf(span);
        fill_rect((int)lroundf(cx - half), y, (int)lroundf(cx + half), y + 1, c);
    }
}

// Wall rectangle on a cell side, ends extended by half the thickness so
// meeting walls close their corners. side is MAZE_N, MAZE_W, MAZE_E or MAZE_S.
static void wall_rect(int c, int r, int side, float out[4])
{
    float h = g.wall / 2.0f;
    float x = g.ox + (float)c * g.cell, y = g.oy + (float)r * g.cell;
    switch (side) {
    case MAZE_N:
    case MAZE_S:
        if (side == MAZE_S) {
            y += g.cell;
        }
        out[0] = x - h;
        out[1] = y - h;
        out[2] = x + g.cell + h;
        out[3] = y + h;
        break;
    default:
        if (side == MAZE_E) {
            x += g.cell;
        }
        out[0] = x - h;
        out[1] = y - h;
        out[2] = x + h;
        out[3] = y + g.cell + h;
        break;
    }
}

// Calls fn for every wall rect of cell (c, r) that this cell owns: its N and W
// sides, plus E/S on the last column/row (other sides belong to neighbours).
static void for_owned_walls(int c, int r, void (*fn)(const float rc[4]))
{
    uint8_t w = g.m.walls[r][c];
    float rc[4];
    if (w & MAZE_N) {
        wall_rect(c, r, MAZE_N, rc);
        fn(rc);
    }
    if (w & MAZE_W) {
        wall_rect(c, r, MAZE_W, rc);
        fn(rc);
    }
    if (c == g.m.cols - 1 && (w & MAZE_E)) {
        wall_rect(c, r, MAZE_E, rc);
        fn(rc);
    }
    if (r == g.m.rows - 1 && (w & MAZE_S)) {
        wall_rect(c, r, MAZE_S, rc);
        fn(rc);
    }
}

static void draw_wall(const float rc[4])
{
    int x0 = (int)lroundf(rc[0]), y0 = (int)lroundf(rc[1]);
    int x1 = (int)lroundf(rc[2]), y1 = (int)lroundf(rc[3]);
    fill_rect(x0, y0, x1, y1, rgb565(COL_WALL));
    fill_rect(x0, y0, x1, y0 + 2, rgb565(COL_WALL_HI)); // lit top edge
}

static void draw_maze(void)
{
    fill_rect(0, 0, AREA_W, AREA_H, rgb565(C_BG));
    fill_rect(g.ox, g.oy, g.ox + g.m.cols * g.cell, g.oy + g.m.rows * g.cell, rgb565(COL_FLOOR));
    float sx = g.ox + (g.m.start_c + 0.5f) * g.cell, sy = g.oy + (g.m.start_r + 0.5f) * g.cell;
    fill_circle(sx, sy, g.r + 4, rgb565(COL_START));
    fill_circle(sx, sy, g.r + 1, rgb565(COL_FLOOR));
    fill_circle(g.gx, g.gy, g.drain_r + 4, rgb565(C_GREEN));
    fill_circle(g.gx, g.gy, g.drain_r, rgb565(COL_HOLE));
    for (int r = 0; r < g.m.rows; r++) {
        for (int c = 0; c < g.m.cols; c++) {
            for_owned_walls(c, r, draw_wall);
        }
    }
    lv_obj_invalidate(g.canvas); // what lv_canvas_set_px() does after a write
}

// --- Physics ---

static inline float clampf(float v, float lo, float hi)
{
    return v < lo ? lo : v > hi ? hi : v;
}

static void collide_rect(const float rc[4])
{
    float qx = clampf(g.px, rc[0], rc[2]), qy = clampf(g.py, rc[1], rc[3]);
    float dx = g.px - qx, dy = g.py - qy, d2 = dx * dx + dy * dy;
    if (d2 >= g.r * g.r) {
        return;
    }
    float nx, ny, pen;
    if (d2 > 1e-6f) {
        float d = sqrtf(d2);
        nx = dx / d;
        ny = dy / d;
        pen = g.r - d;
    } else { // centre inside the wall: leave by the nearest face
        float l = g.px - rc[0], rt = rc[2] - g.px, t = g.py - rc[1], b = rc[3] - g.py;
        float mn = fminf(fminf(l, rt), fminf(t, b));
        nx = mn == l ? -1.0f : mn == rt ? 1.0f : 0.0f;
        ny = nx != 0.0f ? 0.0f : (mn == t ? -1.0f : 1.0f);
        pen = mn + g.r;
    }
    g.px += nx * pen;
    g.py += ny * pen;
    float vn = g.vx * nx + g.vy * ny;
    if (vn < 0) {
        g.vx -= (1.0f + RESTITUTION) * vn * nx;
        g.vy -= (1.0f + RESTITUTION) * vn * ny;
    }
}

static void collide_walls(void)
{
    int ci = (int)floorf((g.px - g.ox) / g.cell), cj = (int)floorf((g.py - g.oy) / g.cell);
    ci = ci < 0 ? 0 : ci >= g.m.cols ? g.m.cols - 1 : ci;
    cj = cj < 0 ? 0 : cj >= g.m.rows ? g.m.rows - 1 : cj;
    for (int r = cj - 1; r <= cj + 1; r++) {
        for (int c = ci - 1; c <= ci + 1; c++) {
            if (r >= 0 && r < g.m.rows && c >= 0 && c < g.m.cols) {
                for_owned_walls(c, r, collide_rect);
            }
        }
    }
}

static float deadzone(float x)
{
    return fabsf(x) < DEADZONE ? 0.0f : x - copysignf(DEADZONE, x);
}

// --- HUD and game flow ---

static void place_ball(void)
{
    lv_obj_set_pos(g.ball, (int32_t)lroundf(g.px - g.r), HUD_H + (int32_t)lroundf(g.py - g.r));
}

static int elapsed_ds(int64_t now)
{
    if (g.state == G_READY) {
        return 0;
    }
    int64_t end = (g.state == G_PLAYING) ? now : g.t_end;
    return (int)((end - g.t_start) / 100000);
}

static void update_time(int64_t now)
{
    if (!imu_ok()) {
        lv_label_set_text(g.hud_time, "IMU not available");
        return;
    }
    if (g.state == G_READY) {
        lv_label_set_text(g.hud_time, "Tilt to roll the ball into the drain");
        return;
    }
    int ds = elapsed_ds(now);
    lv_label_set_text_fmt(g.hud_time, "%d.%d s", ds / 10, ds % 10);
}

static void new_game(int level)
{
    g.level = level;
    int idx = level - 1 < N_LEVELS ? level - 1 : N_LEVELS - 1;
    g.cell = CELL_BY_LEVEL[idx];
    int cols = (AREA_W - 2 * MARGIN) / g.cell, rows = (AREA_H - 2 * MARGIN) / g.cell;
    maze_generate(&g.m, cols, rows, esp_random);
    g.wall = (g.cell / 7) & ~1;
    if (g.wall < 6) {
        g.wall = 6;
    }
    g.ox = (AREA_W - g.m.cols * g.cell) / 2;
    g.oy = (AREA_H - g.m.rows * g.cell) / 2;
    g.r = g.cell * 0.30f;
    g.drain_r = g.cell * 0.36f;
    g.px = g.ox + (g.m.start_c + 0.5f) * g.cell;
    g.py = g.oy + (g.m.start_r + 0.5f) * g.cell;
    g.gx = g.ox + (g.m.goal_c + 0.5f) * g.cell;
    g.gy = g.oy + (g.m.goal_r + 0.5f) * g.cell;
    g.vx = g.vy = 0;
    g.state = G_READY;
    draw_maze();

    int d = (int)lroundf(2 * g.r);
    lv_obj_set_size(g.ball, d, d);
    lv_obj_set_style_opa(g.ball, LV_OPA_COVER, 0);
    lv_obj_set_size(g.shine, d * 2 / 5, d * 2 / 5);
    lv_obj_set_pos(g.shine, d / 5, d / 7);
    ui_set_hidden(g.shine, false);
    ui_set_hidden(g.ball, false);
    place_ball();
    ui_set_hidden(g.win, true);

    lv_label_set_text_fmt(g.hud_level, "Level %d  " LV_SYMBOL_RIGHT "  %d x %d", level, g.m.cols, g.m.rows);
    update_time(esp_timer_get_time());
    ESP_LOGI(TAG, "level %d: %dx%d cells of %d px, path %d cells", level, g.m.cols, g.m.rows, g.cell, g.m.path_len);
}

static void show_win(void)
{
    g.state = G_WON;
    ui_set_hidden(g.ball, true);
    int ds = elapsed_ds(0);
    int li = g.level < N_LEVELS ? g.level : N_LEVELS;
    const char *best;
    char best_buf[40];
    if (g.best_ds[li] == 0 || ds < g.best_ds[li]) {
        best = g.best_ds[li] ? "New best!" : "";
        g.best_ds[li] = ds;
    } else {
        snprintf(best_buf, sizeof(best_buf), "Best %d.%d s", g.best_ds[li] / 10, g.best_ds[li] % 10);
        best = best_buf;
    }
    lv_label_set_text_fmt(g.win_text, "Level %d in %d.%d s\n%d cells to the drain\n%s", g.level, ds / 10, ds % 10,
                          g.m.path_len, best);
    ui_set_hidden(g.win, false);
    lv_obj_move_foreground(g.win);
    ESP_LOGI(TAG, "solved level %d in %d.%d s", g.level, ds / 10, ds % 10);
}

static void drop_exec(void *var, int32_t v) // v: 100 -> 0
{
    (void)var;
    int d = (int)lroundf(2 * g.r * v / 100.0f);
    d = d < 2 ? 2 : d;
    lv_obj_set_size(g.ball, d, d);
    lv_obj_set_pos(g.ball, (int32_t)lroundf(g.gx - d / 2.0f), HUD_H + (int32_t)lroundf(g.gy - d / 2.0f));
    lv_obj_set_style_opa(g.ball, (lv_opa_t)(105 + v * 150 / 100), 0);
}

static void drop_done(lv_anim_t *a)
{
    (void)a;
    show_win();
}

static void start_drop(int64_t now)
{
    g.state = G_DROPPING;
    g.t_end = now;
    update_time(now);
    ui_set_hidden(g.shine, true);
    lv_anim_t a;
    lv_anim_init(&a);
    lv_anim_set_var(&a, g.ball);
    lv_anim_set_values(&a, 100, 0);
    lv_anim_set_duration(&a, 450);
    lv_anim_set_path_cb(&a, lv_anim_path_ease_in);
    lv_anim_set_exec_cb(&a, drop_exec);
    lv_anim_set_completed_cb(&a, drop_done);
    lv_anim_start(&a);
}

static void tick(lv_timer_t *t)
{
    (void)t;
    int64_t now = esp_timer_get_time();
    float dt = (now - g.t_last) / 1e6f;
    g.t_last = now;
    dt = clampf(dt, 0.0f, 0.05f);

    float a[3];
    if (!imu_get_accel(a)) {
        return;
    }
    for (int i = 0; i < 3; i++) {
        g.filt[i] = g.have_filt ? g.filt[i] + LPF * (a[i] - g.filt[i]) : a[i];
    }
    g.have_filt = true;
    if (g.need_zero) {
        memcpy(g.ref, g.filt, sizeof(g.ref));
        g.need_zero = false;
        ESP_LOGI(TAG, "zero tilt at %.3f %.3f %.3f g", g.ref[0], g.ref[1], g.ref[2]);
    }
#if LOG_ACCEL
    if (++g.frames % 30 == 0) {
        ESP_LOGI(TAG, "accel %+.3f %+.3f %+.3f g", g.filt[0], g.filt[1], g.filt[2]);
    }
#endif
    if (g.state != G_READY && g.state != G_PLAYING) {
        return;
    }

    // The accelerometer reads specific force, opposite to gravity: tipping
    // the right edge down makes the screen-right reading go negative.
    float tr = SG_RIGHT * (g.filt[AX_RIGHT] - g.ref[AX_RIGHT]);
    float td = SG_DOWN * (g.filt[AX_DOWN] - g.ref[AX_DOWN]);
    float ax = -deadzone(tr) * GAIN, ay = -deadzone(td) * GAIN;

    float ddx = g.gx - g.px, ddy = g.gy - g.py;
    float dd = sqrtf(ddx * ddx + ddy * ddy);
    if (dd < g.drain_r) { // over the hole: its edge tips the ball inward
        ax += ddx * DRAIN_PULL;
        ay += ddy * DRAIN_PULL;
    }

    g.vx += ax * dt;
    g.vy += ay * dt;
    float decay = expf(-FRICTION * dt);
    g.vx *= decay;
    g.vy *= decay;
    float sp = sqrtf(g.vx * g.vx + g.vy * g.vy);
    if (sp > VMAX) {
        g.vx *= VMAX / sp;
        g.vy *= VMAX / sp;
        sp = VMAX;
    }
    int steps = (int)ceilf(sp * dt / (g.r * 0.4f));
    steps = steps < 1 ? 1 : steps > 24 ? 24 : steps;
    float h = dt / steps;
    for (int s = 0; s < steps; s++) {
        g.px += g.vx * h;
        g.py += g.vy * h;
        collide_walls();
        collide_walls(); // second pass settles corners
    }
    place_ball();

    if (g.state == G_READY && sp > 15.0f) {
        g.state = G_PLAYING;
        g.t_start = now;
    }
    ddx = g.gx - g.px;
    ddy = g.gy - g.py;
    if (g.state == G_PLAYING && ddx * ddx + ddy * ddy < (g.drain_r * 0.45f) * (g.drain_r * 0.45f)) {
        start_drop(now);
        return;
    }
    if (g.frames % 6 == 0 || g.state == G_READY) {
        update_time(now);
    }
}

static void on_new(lv_event_t *e)
{
    (void)e;
    new_game(g.level);
}

static void on_next(lv_event_t *e)
{
    (void)e;
    new_game(g.level + 1);
}

static void on_zero(lv_event_t *e)
{
    (void)e;
    g.need_zero = true;
}

static lv_obj_t *hud_button(lv_obj_t *parent, const char *text, lv_event_cb_t cb)
{
    lv_obj_t *b = ui_button(parent, text, C_RAISED, cb);
    lv_obj_set_style_pad_ver(b, 8, 0);
    lv_obj_set_style_pad_hor(b, 20, 0);
    return b;
}

void game_maze_create(lv_obj_t *parent)
{
    lv_obj_set_style_bg_color(parent, lv_color_hex(C_BG), 0);
    lv_obj_set_style_bg_opa(parent, LV_OPA_COVER, 0);
    lv_obj_remove_flag(parent, LV_OBJ_FLAG_SCROLLABLE);

    g.buf = lv_draw_buf_create(AREA_W, AREA_H, LV_COLOR_FORMAT_RGB565, LV_STRIDE_AUTO);
    if (!g.buf) {
        ui_label(parent, &lv_font_montserrat_28, C_RED, "Maze: out of memory");
        ESP_LOGE(TAG, "canvas buffer allocation failed");
        return;
    }
    g.canvas = lv_canvas_create(parent);
    lv_canvas_set_draw_buf(g.canvas, g.buf);
    lv_obj_set_pos(g.canvas, 0, HUD_H);

    // HUD.
    lv_obj_t *title = ui_label(parent, &lv_font_montserrat_36, C_TEXT, "Maze");
    lv_obj_set_pos(title, 24, 12);
    g.hud_level = ui_label(parent, &lv_font_montserrat_20, C_MUTED, "");
    lv_obj_align_to(g.hud_level, title, LV_ALIGN_OUT_RIGHT_BOTTOM, 20, -6);
    g.hud_time = ui_label(parent, &lv_font_montserrat_28, C_TEXT, "");
    lv_obj_align(g.hud_time, LV_ALIGN_TOP_MID, 0, 16);
    lv_obj_t *btns = ui_row_box(parent, 12);
    lv_obj_align(btns, LV_ALIGN_TOP_RIGHT, -16, 6);
    hud_button(btns, "Zero tilt", on_zero);
    hud_button(btns, LV_SYMBOL_REFRESH "  New maze", on_new);

    // Ball: vertical gradient plus a highlight, reads as a steel ball.
    g.ball = lv_obj_create(parent);
    lv_obj_remove_style_all(g.ball);
    lv_obj_remove_flag(g.ball, LV_OBJ_FLAG_CLICKABLE | LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_style_radius(g.ball, LV_RADIUS_CIRCLE, 0);
    lv_obj_set_style_bg_opa(g.ball, LV_OPA_COVER, 0);
    lv_obj_set_style_bg_color(g.ball, lv_color_hex(0xF0F3F6), 0);
    lv_obj_set_style_bg_grad_color(g.ball, lv_color_hex(0x57606A), 0);
    lv_obj_set_style_bg_grad_dir(g.ball, LV_GRAD_DIR_VER, 0);
    g.shine = lv_obj_create(g.ball);
    lv_obj_remove_style_all(g.shine);
    lv_obj_remove_flag(g.shine, LV_OBJ_FLAG_CLICKABLE | LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_style_radius(g.shine, LV_RADIUS_CIRCLE, 0);
    lv_obj_set_style_bg_opa(g.shine, LV_OPA_70, 0);
    lv_obj_set_style_bg_color(g.shine, lv_color_hex(0xFFFFFF), 0);

    // Win panel.
    g.win = ui_box(parent);
    lv_obj_set_size(g.win, 560, LV_SIZE_CONTENT);
    lv_obj_set_style_bg_color(g.win, lv_color_hex(C_CARD), 0);
    lv_obj_set_style_bg_opa(g.win, LV_OPA_COVER, 0);
    lv_obj_set_style_border_color(g.win, lv_color_hex(C_GREEN), 0);
    lv_obj_set_style_border_width(g.win, 2, 0);
    lv_obj_set_style_radius(g.win, 18, 0);
    lv_obj_set_style_pad_all(g.win, 28, 0);
    lv_obj_set_style_pad_row(g.win, 14, 0);
    lv_obj_set_flex_flow(g.win, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_flex_align(g.win, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_add_flag(g.win, LV_OBJ_FLAG_CLICKABLE); // keep taps off the maze below
    lv_obj_center(g.win);
    g.win_title = ui_label(g.win, &lv_font_montserrat_48, C_GREEN, "Solved!");
    g.win_text = ui_label(g.win, &lv_font_montserrat_28, C_TEXT, "");
    lv_obj_set_style_text_align(g.win_text, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_t *row = ui_row_box(g.win, 16);
    lv_obj_set_style_pad_top(row, 10, 0);
    ui_button(row, "Next level  " LV_SYMBOL_RIGHT, C_BTN_PRIMARY, on_next);
    ui_button(row, "Same level", C_RAISED, on_new);

    g.timer = lv_timer_create(tick, FRAME_MS, NULL);
    lv_timer_pause(g.timer);
    new_game(1);
}

void game_maze_set_active(bool on)
{
    if (!g.timer || on == g.active) {
        return;
    }
    g.active = on;
    imu_set_active(on);
    int64_t now = esp_timer_get_time();
    if (on) {
        if (g.state == G_PLAYING) {
            g.t_start += now - g.t_paused; // time away does not count
        }
        g.need_zero = true;
        g.have_filt = false;
        g.t_last = now;
        lv_timer_resume(g.timer);
        ESP_LOGI(TAG, "active");
    } else {
        g.t_paused = now;
        lv_timer_pause(g.timer);
    }
}
