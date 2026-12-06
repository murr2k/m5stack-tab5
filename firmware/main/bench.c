#include "bench.h"

#include <stdlib.h>
#include <string.h>
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "sdkconfig.h"

#if CONFIG_APP_BENCH

static const char *TAG = "bench";

#define MAX_SAMPLES 64
#define MAX_FRAMES 256
#define SWIPE_TIMEOUT_MS 3000

static lv_display_t *s_disp;
static lv_obj_t *s_tv;
static bench_lock_fn s_lock;
static TaskHandle_t s_task;

// Frame log, filled from display events while a swipe runs.
static volatile bool s_rec;
// Single refresh: set by the bench under the LVGL lock, cleared by the event
// handler once a refresh that rendered something has finished.
static volatile bool s_wait_refr, s_rendered;
static int64_t s_refr_done_t;
static int64_t s_frame_t[MAX_FRAMES];
static int64_t s_busy_us, s_refr_t0;
static volatile int s_nframes;

static void disp_ev(lv_event_t *e)
{
    lv_event_code_t c = lv_event_get_code(e);
    int64_t now = esp_timer_get_time();
    if (c == LV_EVENT_REFR_START) {
        s_refr_t0 = now;
    } else if (c == LV_EVENT_RENDER_READY) {
        if (s_rec && s_nframes < MAX_FRAMES) {
            s_frame_t[s_nframes++] = now;
        }
        s_rendered = true;
    } else if (c == LV_EVENT_REFR_READY) {
        if (s_rec) {
            s_busy_us += now - s_refr_t0;
        }
        if (s_wait_refr && s_rendered) {
            s_wait_refr = false;
            s_refr_done_t = now;
            xTaskNotifyGive(s_task);
        }
    }
}

static void on_scroll_end(lv_event_t *e)
{
    (void)e;
    if (s_rec) {
        xTaskNotifyGive(s_task);
    }
}

static int cmp_i64(const void *a, const void *b)
{
    int64_t x = *(const int64_t *)a, y = *(const int64_t *)b;
    return (x > y) - (x < y);
}

typedef struct {
    double med, p95, max, mean;
} stats_t;

static stats_t stats(int64_t *v, int n)
{
    stats_t s = {0};
    if (n <= 0) {
        return s;
    }
    int64_t sum = 0;
    for (int i = 0; i < n; i++) {
        sum += v[i];
    }
    qsort(v, (size_t)n, sizeof(v[0]), cmp_i64);
    s.med = v[n / 2] / 1000.0;
    s.p95 = v[(n * 95) / 100 < n ? (n * 95) / 100 : n - 1] / 1000.0;
    s.max = v[n - 1] / 1000.0;
    s.mean = (double)sum / n / 1000.0;
    return s;
}

// Invalidates the given area (NULL = whole screen) and waits until LVGL's own
// task has rendered and flushed it, as for any UI change: the time includes
// waiting for the next refresh timer tick (16 ms period). Returns us.
static int64_t refresh(const lv_area_t *a)
{
    ulTaskNotifyTake(pdTRUE, 0);
    s_lock(true);
    lv_obj_t *scr = lv_display_get_screen_active(s_disp);
    if (a) {
        lv_obj_invalidate_area(scr, a);
    } else {
        lv_obj_invalidate(scr);
    }
    s_rendered = false;
    s_wait_refr = true;
    int64_t t0 = esp_timer_get_time();
    s_lock(false);
    if (ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(2000)) == 0) {
        ESP_LOGW(TAG, "refresh did not complete within 2 s");
        s_lock(true);
        s_wait_refr = false;
        s_lock(false);
        return 2000000;
    }
    return s_refr_done_t - t0;
}

// n refreshes. gap_ms > 0: idle before each, so every frame starts with the
// pipeline drained (latency). gap_ms == 0: back to back (throughput).
static void run_refresh(const char *name, const lv_area_t *a, int n, int gap_ms)
{
    static int64_t v[MAX_SAMPLES];
    n = n > MAX_SAMPLES ? MAX_SAMPLES : n;
    int64_t t0 = esp_timer_get_time();
    for (int i = 0; i < n; i++) {
        if (gap_ms) {
            vTaskDelay(pdMS_TO_TICKS(gap_ms));
        } else {
            taskYIELD();
        }
        v[i] = refresh(a);
    }
    int64_t total = esp_timer_get_time() - t0 - (int64_t)n * gap_ms * 1000;
    stats_t s = stats(v, n);
    ESP_LOGI(TAG, "BENCH %-10s n=%d med=%.1f p95=%.1f max=%.1f ms | %.1f frames/s", name, n, s.med, s.p95, s.max,
             n * 1e6 / (double)total);
}

static void run_swipes(int round_trips)
{
    static int64_t dur[MAX_SAMPLES], fps_m[MAX_SAMPLES], gap[MAX_FRAMES]; // fps_m: frames/s x 1000
    static int64_t gaps_all[MAX_SAMPLES], gaps_max[MAX_SAMPLES];
    int n = 0, frames_total = 0, late = 0;
    int64_t busy_total = 0, dur_total = 0;
    for (int r = 0; r < round_trips * 2 && n < MAX_SAMPLES; r++) {
        uint32_t tile = (r % 2 == 0) ? 1 : 0;
        ulTaskNotifyTake(pdTRUE, 0);
        s_lock(true);
        s_nframes = 0;
        s_busy_us = 0;
        s_rec = true;
        int64_t t0 = esp_timer_get_time();
        lv_tileview_set_tile_by_index(s_tv, tile, 0, LV_ANIM_ON);
        s_lock(false);
        bool done = ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(SWIPE_TIMEOUT_MS)) > 0;
        int64_t t1 = esp_timer_get_time();
        s_lock(true);
        s_rec = false;
        int nf = s_nframes;
        int64_t busy = s_busy_us;
        s_lock(false);
        if (!done) {
            ESP_LOGW(TAG, "swipe %d: no scroll end within %d ms", r, SWIPE_TIMEOUT_MS);
        }
        dur[n] = t1 - t0;
        fps_m[n] = (int64_t)nf * 1000000000LL / (t1 - t0);
        // Frame intervals, counting the start of the swipe as the first edge.
        int64_t prev = t0, worst = 0;
        for (int i = 0; i < nf; i++) {
            gap[i] = s_frame_t[i] - prev;
            prev = s_frame_t[i];
            worst = gap[i] > worst ? gap[i] : worst;
            if (gap[i] > 2 * 16667) {
                late++;
            }
        }
        stats_t g = stats(gap, nf);
        gaps_all[n] = (int64_t)(g.med * 1000);
        gaps_max[n] = worst;
        frames_total += nf;
        busy_total += busy;
        dur_total += t1 - t0;
        n++;
        vTaskDelay(pdMS_TO_TICKS(400)); // let the maze start or stop and settle
    }
    stats_t d = stats(dur, n), f = stats(fps_m, n), gm = stats(gaps_all, n), gx = stats(gaps_max, n);
    // stats() sorts in place: fps_m[0] is now the slowest swipe.
    ESP_LOGI(TAG,
             "BENCH swipe      n=%d dur med=%.0f ms | frames/s med=%.1f min=%.1f max=%.1f | interval med=%.1f, "
             "worst med=%.1f max=%.1f ms | %d of %d late (>33 ms) | LVGL busy %.0f%%",
             n, d.med, f.med, fps_m[0] / 1000.0, f.max, gm.med, gx.med, gx.max, late, frames_total,
             dur_total ? 100.0 * busy_total / dur_total : 0.0);
}

static void bench_task(void *arg)
{
    (void)arg;
    vTaskDelay(pdMS_TO_TICKS(CONFIG_APP_BENCH_DELAY_S * 1000));
    ESP_LOGI(TAG, "BENCH start (internal free %u, PSRAM free %u)",
             (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL), (unsigned)heap_caps_get_free_size(MALLOC_CAP_SPIRAM));
    s_lock(true);
    lv_display_add_event_cb(s_disp, disp_ev, LV_EVENT_ALL, NULL);
    lv_obj_add_event_cb(s_tv, on_scroll_end, LV_EVENT_SCROLL_END, NULL);
    lv_tileview_set_tile_by_index(s_tv, 0, 0, LV_ANIM_OFF);
    s_lock(false);
    vTaskDelay(pdMS_TO_TICKS(500));

    // A 160x60 patch on the status tile: a label update or key press.
    // Two passes: the first may overlap Wi-Fi and tailnet bring-up (TLS and
    // WireGuard handshakes); the second runs on a settled system.
    const lv_area_t small = {100, 300, 259, 359};
    for (int pass = 1; pass <= 2; pass++) {
        if (pass == 2) {
            vTaskDelay(pdMS_TO_TICKS(30000));
        }
        ESP_LOGI(TAG, "BENCH pass %d", pass);
        run_refresh("full-lat", NULL, 20, 100);
        run_refresh("full-thr", NULL, 30, 0);
        run_refresh("small-lat", &small, 40, 50);
        run_refresh("small-thr", &small, 60, 0);
        run_swipes(6);
    }

    s_lock(true);
    lv_display_remove_event_cb_with_user_data(s_disp, disp_ev, NULL);
    lv_obj_remove_event_cb(s_tv, on_scroll_end);
    lv_tileview_set_tile_by_index(s_tv, 0, 0, LV_ANIM_OFF);
    s_lock(false);
    ESP_LOGI(TAG, "BENCH done (internal free %u, lowest since boot %u, largest block %u)",
             (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL),
             (unsigned)heap_caps_get_minimum_free_size(MALLOC_CAP_INTERNAL),
             (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL));
    s_task = NULL;
    vTaskDelete(NULL);
}

void bench_start(lv_display_t *disp, lv_obj_t *tv, bench_lock_fn lock)
{
    s_disp = disp;
    s_tv = tv;
    s_lock = lock;
    xTaskCreate(bench_task, "bench", 6144, NULL, 3, &s_task);
}

#else

void bench_start(lv_display_t *disp, lv_obj_t *tv, bench_lock_fn lock)
{
    (void)disp;
    (void)tv;
    (void)lock;
}

#endif
