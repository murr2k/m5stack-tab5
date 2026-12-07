#include "disp_pipe.h"

#include <string.h>
#include "bsp/display.h"
#include "driver/ppa.h"
#include "esp_attr.h"
#include "esp_heap_caps.h"
#include "esp_lcd_mipi_dsi.h"
#include "esp_log.h"
#include "esp_lvgl_port.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "sdkconfig.h"

static const char *TAG = "disp";

#if CONFIG_BSP_LCD_DPI_BUFFER_NUMS != 3
#error "disp_pipe needs three DPI frame buffers (CONFIG_BSP_LCD_DPI_BUFFER_NUMS=3)"
#endif

#define PANEL_W BSP_LCD_H_RES // 720, physical (portrait)
#define PANEL_H BSP_LCD_V_RES // 1280
#define UI_W PANEL_H          // LVGL's landscape view
#define UI_H PANEL_W
#define NFB 3
#define STRIPE_ROWS 24                    // 1280 x 24 x 2 B = 60 KB per strip buffer
#define INTERNAL_KEEP_FREE (100 * 1024)   // leave this much internal RAM for Wi-Fi, lwIP, tasks
#define MAX_RECTS 16
#define VSYNC_TIMEOUT_MS 50

// Screen regions, in panel (portrait) coordinates.
typedef struct {
    int n;
    bool full;
    lv_area_t r[MAX_RECTS];
} rects_t;

static esp_lcd_panel_handle_t s_panel;
static ppa_client_handle_t s_srm;
static uint8_t *s_fb[NFB];
static size_t s_fb_size;
static rects_t s_stale[NFB]; // where each frame buffer lacks the latest content
static rects_t s_frame;      // what the frame being drawn has written so far
static bool s_frame_full;    // this frame redraws the whole screen
static int s_shown;          // frame buffer last handed to the DSI DMA
static int s_back = -1;      // frame buffer being drawn; -1 between frames
static uint32_t s_free_at[NFB];
static volatile uint32_t s_vsync;
static SemaphoreHandle_t s_vsync_sem;
static SemaphoreHandle_t s_ppa_sem; // given by the PPA when a strip is done
static volatile bool s_ppa_busy;
static disp_pipe_stats_t s_stats;

static bool covers_panel(const lv_area_t *a)
{
    return a->x1 <= 0 && a->y1 <= 0 && a->x2 >= PANEL_W - 1 && a->y2 >= PANEL_H - 1;
}

static bool contains(const lv_area_t *outer, const lv_area_t *in)
{
    return in->x1 >= outer->x1 && in->y1 >= outer->y1 && in->x2 <= outer->x2 && in->y2 <= outer->y2;
}

static void rects_add(rects_t *s, const lv_area_t *a)
{
    if (s->full) {
        return;
    }
    if (covers_panel(a)) {
        s->full = true;
        return;
    }
    for (int i = 0; i < s->n; i++) {
        lv_area_t *r = &s->r[i];
        if (contains(r, a)) {
            return;
        }
        // Strips of one LVGL area arrive side by side: join them.
        if (r->y1 == a->y1 && r->y2 == a->y2 && r->x2 + 1 >= a->x1 && a->x2 + 1 >= r->x1) {
            r->x1 = LV_MIN(r->x1, a->x1);
            r->x2 = LV_MAX(r->x2, a->x2);
            return;
        }
        if (r->x1 == a->x1 && r->x2 == a->x2 && r->y2 + 1 >= a->y1 && a->y2 + 1 >= r->y1) {
            r->y1 = LV_MIN(r->y1, a->y1);
            r->y2 = LV_MAX(r->y2, a->y2);
            return;
        }
    }
    if (s->n == MAX_RECTS) {
        s->full = true; // too fragmented: treat as the whole screen
        return;
    }
    s->r[s->n++] = *a;
}

static void rects_merge(rects_t *dst, const rects_t *src)
{
    if (src->full) {
        dst->full = true;
        return;
    }
    for (int i = 0; i < src->n && !dst->full; i++) {
        rects_add(dst, &src->r[i]);
    }
}

static void ppa_wait(void);

// PPA scale-rotate-mirror unit: DMA block copy, rotated or not, into a frame
// buffer. Always queued (PPA_TRANS_MODE_NON_BLOCKING); on_ppa_done() reports
// the end, and wait = true sleeps until then. Do not mix in the driver's
// blocking mode on this client: before upstream 9da8ff53 the ISR gives a per-
// transaction semaphore that queued callers never take, so a later blocking
// call on the recycled transaction can return before the PPA has finished.
static esp_err_t srm(const void *in, uint32_t in_w, uint32_t in_h, const lv_area_t *in_blk, uint8_t *out,
                     uint32_t out_x, uint32_t out_y, ppa_srm_rotation_angle_t angle, bool wait)
{
    ppa_srm_oper_config_t op = {
        .in = {
            .buffer = in,
            .pic_w = in_w,
            .pic_h = in_h,
            .block_w = (uint32_t)lv_area_get_width(in_blk),
            .block_h = (uint32_t)lv_area_get_height(in_blk),
            .block_offset_x = (uint32_t)in_blk->x1,
            .block_offset_y = (uint32_t)in_blk->y1,
            .srm_cm = PPA_SRM_COLOR_MODE_RGB565,
        },
        .out = {
            .buffer = out,
            .buffer_size = s_fb_size,
            .pic_w = PANEL_W,
            .pic_h = PANEL_H,
            .block_offset_x = out_x,
            .block_offset_y = out_y,
            .srm_cm = PPA_SRM_COLOR_MODE_RGB565,
        },
        .rotation_angle = angle,
        .scale_x = 1.0f,
        .scale_y = 1.0f,
        .mode = PPA_TRANS_MODE_NON_BLOCKING,
    };
    ppa_wait(); // one transaction at a time (max_pending_trans_num = 1)
    s_ppa_busy = true;
    esp_err_t err = ppa_do_scale_rotate_mirror(s_srm, &op);
    if (err != ESP_OK) {
        s_ppa_busy = false;
    } else if (wait) {
        ppa_wait();
    }
    return err;
}

static IRAM_ATTR bool on_ppa_done(ppa_client_handle_t client, ppa_event_data_t *ev, void *ctx)
{
    (void)client;
    (void)ev;
    (void)ctx;
    BaseType_t woken = pdFALSE;
    if (s_ppa_busy) {
        s_ppa_busy = false;
        xSemaphoreGiveFromISR(s_ppa_sem, &woken);
    }
    return woken == pdTRUE;
}

// Sleeps until the queued PPA transaction is done. Loops on the flag, not
// the semaphore alone: a give with nobody waiting stays pending.
static void ppa_wait(void)
{
    int waited = 0;
    while (s_ppa_busy) {
        if (xSemaphoreTake(s_ppa_sem, pdMS_TO_TICKS(100)) != pdTRUE && ++waited == 10) {
            ESP_LOGE(TAG, "PPA transaction not done after 1 s (PPA hang?)");
        }
    }
}

// LVGL calls this before it hands over the next strip, and so before it
// reuses the strip buffer the PPA may still be reading.
static void flush_wait_cb(lv_display_t *disp)
{
    (void)disp;
    ppa_wait();
}

static void copy_region(int from, int to, const lv_area_t *a)
{
    srm(s_fb[from], PANEL_W, PANEL_H, a, s_fb[to], (uint32_t)a->x1, (uint32_t)a->y1, PPA_SRM_ROTATION_ANGLE_0, true);
    s_stats.repair_kpx += lv_area_get_size(a) / 1000;
}

static IRAM_ATTR bool on_vsync(esp_lcd_panel_handle_t panel, esp_lcd_dpi_panel_event_data_t *edata, void *ctx)
{
    (void)panel;
    (void)edata;
    (void)ctx;
    s_vsync++;
    BaseType_t woken = pdFALSE;
    xSemaphoreGiveFromISR(s_vsync_sem, &woken);
    return woken == pdTRUE;
}

// First strip of a frame: choose a frame buffer the DMA no longer reads and
// bring it up to date with the frames drawn since it was last used.
static void begin_frame(void)
{
    int64_t t0 = esp_timer_get_time();
    int b = -1;
    for (int tries = 0; b < 0; tries++) {
        uint32_t v = s_vsync;
        for (int i = 1; i < NFB; i++) {
            int c = (s_shown + i) % NFB;
            if ((int32_t)(v - s_free_at[c]) >= 0) {
                b = c;
                break;
            }
        }
        if (b < 0 && xSemaphoreTake(s_vsync_sem, pdMS_TO_TICKS(VSYNC_TIMEOUT_MS)) != pdTRUE && tries > 2) {
            ESP_LOGW(TAG, "no vsync for %d ms, drawing anyway", VSYNC_TIMEOUT_MS * tries);
            b = (s_shown + 1) % NFB;
        }
    }
    s_stats.vwait_ms += (uint32_t)((esp_timer_get_time() - t0) / 1000);
    s_back = b;

    rects_t *st = &s_stale[b];
    int64_t t1 = esp_timer_get_time();
    if (!s_frame_full) {
        if (st->full) {
            lv_area_t all = {0, 0, PANEL_W - 1, PANEL_H - 1};
            copy_region(s_shown, b, &all);
        } else {
            for (int i = 0; i < st->n; i++) {
                copy_region(s_shown, b, &st->r[i]);
            }
        }
    }
    memset(st, 0, sizeof(*st));
    s_stats.repair_us += (uint32_t)(esp_timer_get_time() - t1);
}

// Last strip: the frame is complete in s_back. Hand it to the DSI DMA, which
// switches buffers at the end of the frame it is sending.
static void end_frame(void)
{
    for (int j = 0; j < NFB; j++) {
        if (j != s_back) {
            rects_merge(&s_stale[j], &s_frame);
        }
    }
    // The old buffer is still read until the DMA restarts on the new one; two
    // vsyncs from now that has certainly happened.
    s_free_at[s_shown] = s_vsync + 2;
    // A pointer inside a frame buffer makes draw_bitmap select that buffer
    // (no copy). One line keeps its cache write-back trivial: the PPA wrote
    // the pixels by DMA, so the CPU cache holds none of them.
    esp_lcd_panel_draw_bitmap(s_panel, 0, 0, 1, 1, s_fb[s_back]);
    s_shown = s_back;
    s_back = -1;
    memset(&s_frame, 0, sizeof(s_frame));
    s_frame_full = false;
    s_stats.frames++;
}

static void flush_cb(lv_display_t *disp, const lv_area_t *area, uint8_t *px)
{
    if (s_back < 0) {
        begin_frame();
    }
    // LV_DISPLAY_ROTATION_90: UI (x, y) lands on panel (y, UI_W - 1 - x).
    int32_t w = lv_area_get_width(area);
    int32_t h = lv_area_get_height(area);
    lv_area_t src = {0, 0, w - 1, h - 1};
    lv_area_t dst = {area->y1, UI_W - 1 - area->x2, area->y2, UI_W - 1 - area->x1};
    // Strips are queued: LVGL renders the next one into its other buffer
    // while the PPA rotates this one, and waits in flush_wait_cb() before
    // the next hand-over. The last strip blocks, so the frame is complete
    // before it is shown.
    bool last = lv_display_flush_is_last(disp);
    esp_err_t err = srm(px, (uint32_t)w, (uint32_t)h, &src, s_fb[s_back], (uint32_t)dst.x1, (uint32_t)dst.y1,
                        PPA_SRM_ROTATION_ANGLE_90, last);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "PPA rotate failed: %s", esp_err_to_name(err));
    }
    rects_add(&s_frame, &dst);
    if (last) {
        end_frame();
        lv_display_flush_ready(disp);
    }
    // Otherwise LVGL's flushing flag stays set until flush_wait_cb() returns.
}

static void on_invalidate(lv_event_t *e)
{
    const lv_area_t *a = lv_event_get_param(e);
    if (a && a->x1 <= 0 && a->y1 <= 0 && a->x2 >= UI_W - 1 && a->y2 >= UI_H - 1) {
        s_frame_full = true; // no need to repair the back buffer first
    }
    lvgl_port_task_wake(LVGL_PORT_EVENT_DISPLAY, NULL);
}

static void on_refr_request(lv_event_t *e)
{
    (void)e;
    lvgl_port_task_wake(LVGL_PORT_EVENT_DISPLAY, NULL);
}

lv_display_t *disp_pipe_create(esp_lcd_panel_handle_t panel)
{
    s_panel = panel;
    s_fb_size = (size_t)PANEL_W * PANEL_H * 2;
    ESP_ERROR_CHECK(esp_lcd_dpi_panel_get_frame_buffer(panel, NFB, (void **)&s_fb[0], (void **)&s_fb[1],
                                                       (void **)&s_fb[2]));
    const ppa_client_config_t pcfg = {
        .oper_type = PPA_OPERATION_SRM,
        .max_pending_trans_num = 1,
    };
    ESP_ERROR_CHECK(ppa_register_client(&pcfg, &s_srm));
    s_ppa_sem = xSemaphoreCreateBinary();
    const ppa_event_callbacks_t pcbs = {.on_trans_done = on_ppa_done};
    ESP_ERROR_CHECK(ppa_client_register_event_callbacks(s_srm, &pcbs));
    s_vsync_sem = xSemaphoreCreateBinary();
    // on_frame_buf_complete fires where IDF 5.5's on_refresh_done did: when the
    // DMA has read a whole frame buffer (the driver also treats it as vsync).
    const esp_lcd_dpi_panel_event_callbacks_t cbs = {.on_frame_buf_complete = on_vsync};
    ESP_ERROR_CHECK(esp_lcd_dpi_panel_register_event_callbacks(panel, &cbs, NULL));

    // Strip buffers: internal RAM renders fastest; fall back to PSRAM (a strip
    // still fits the L2 cache) rather than starve Wi-Fi and the network stack.
    size_t bytes = (size_t)UI_W * STRIPE_ROWS * 2;
    uint32_t caps = MALLOC_CAP_INTERNAL | MALLOC_CAP_DMA;
    const char *where = "internal";
    if (heap_caps_get_free_size(MALLOC_CAP_INTERNAL) < 2 * bytes + INTERNAL_KEEP_FREE) {
        caps = MALLOC_CAP_SPIRAM;
        where = "PSRAM";
    }
    void *buf1 = heap_caps_aligned_alloc(64, bytes, caps);
    void *buf2 = heap_caps_aligned_alloc(64, bytes, caps);
    if (!buf1 || !buf2) {
        ESP_LOGE(TAG, "strip buffers (%u B, %s) failed", (unsigned)bytes, where);
        abort();
    }

    lvgl_port_lock(0);
    lv_display_t *disp = lv_display_create(PANEL_W, PANEL_H);
    lv_display_set_color_format(disp, LV_COLOR_FORMAT_RGB565);
    lv_display_set_buffers(disp, buf1, buf2, bytes, LV_DISPLAY_RENDER_MODE_PARTIAL);
    lv_display_set_flush_cb(disp, flush_cb);
    lv_display_set_flush_wait_cb(disp, flush_wait_cb);
    lv_display_add_event_cb(disp, on_invalidate, LV_EVENT_INVALIDATE_AREA, NULL);
    lv_display_add_event_cb(disp, on_refr_request, LV_EVENT_REFR_REQUEST, NULL);
    lv_display_set_rotation(disp, LV_DISPLAY_ROTATION_90);
    lvgl_port_unlock();
    ESP_LOGI(TAG, "%dx%d via PPA into %d frame buffers; strips %dx%d x2 in %s", UI_W, UI_H, NFB, UI_W, STRIPE_ROWS,
             where);
    return disp;
}

void disp_pipe_get_stats(disp_pipe_stats_t *out)
{
    *out = s_stats;
    out->vsyncs = s_vsync;
}
