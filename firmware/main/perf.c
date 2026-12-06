#include "perf.h"

#if CONFIG_APP_PERF_TRACE

#include <stdlib.h>
#include <string.h>
#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "disp_pipe.h"
#include "touch.h"

static const char *TAG = "perf";

#define PROBE_MS 10
#define MAX_TASKS 48

typedef struct {
    uint32_t frames;     // refreshes that rendered something
    int64_t refr_us, refr_max;
    int64_t render_us, render_max;
    int64_t flush_us, flush_max; // flush_cb itself (rotation, copy kick-off)
    int64_t wait_us, wait_max;   // waiting for the previous flush to finish
    uint64_t px;
    uint32_t reads, pressed;
    int64_t read_us, read_max;
    int64_t late_max; // LVGL timer lateness
    uint32_t late_20;  // probe periods more than 20 ms late
} win_t;

static portMUX_TYPE s_mux = portMUX_INITIALIZER_UNLOCKED;
static win_t s_w;
static int64_t s_refr_t0, s_render_t0, s_flush_t0, s_wait_t0, s_probe_last;
static bool s_rendered;
static lv_indev_read_cb_t s_orig_read;

#define MAXV(a, b) ((a) > (b) ? (a) : (b))

static void disp_ev(lv_event_t *e)
{
    int64_t now = esp_timer_get_time();
    int64_t d;
    switch (lv_event_get_code(e)) {
    case LV_EVENT_REFR_START:
        s_refr_t0 = now;
        s_rendered = false;
        break;
    case LV_EVENT_REFR_READY:
        if (s_rendered) {
            d = now - s_refr_t0;
            portENTER_CRITICAL(&s_mux);
            s_w.frames++;
            s_w.refr_us += d;
            s_w.refr_max = MAXV(s_w.refr_max, d);
            portEXIT_CRITICAL(&s_mux);
        }
        break;
    case LV_EVENT_RENDER_START:
        s_render_t0 = now;
        s_rendered = true;
        break;
    case LV_EVENT_RENDER_READY:
        d = now - s_render_t0;
        portENTER_CRITICAL(&s_mux);
        s_w.render_us += d;
        s_w.render_max = MAXV(s_w.render_max, d);
        portEXIT_CRITICAL(&s_mux);
        break;
    case LV_EVENT_FLUSH_START: {
        s_flush_t0 = now;
        const lv_area_t *a = lv_event_get_param(e);
        if (a) {
            portENTER_CRITICAL(&s_mux);
            s_w.px += (uint64_t)lv_area_get_size(a);
            portEXIT_CRITICAL(&s_mux);
        }
        break;
    }
    case LV_EVENT_FLUSH_FINISH:
        d = now - s_flush_t0;
        portENTER_CRITICAL(&s_mux);
        s_w.flush_us += d;
        s_w.flush_max = MAXV(s_w.flush_max, d);
        portEXIT_CRITICAL(&s_mux);
        break;
    case LV_EVENT_FLUSH_WAIT_START:
        s_wait_t0 = now;
        break;
    case LV_EVENT_FLUSH_WAIT_FINISH:
        d = now - s_wait_t0;
        portENTER_CRITICAL(&s_mux);
        s_w.wait_us += d;
        s_w.wait_max = MAXV(s_w.wait_max, d);
        portEXIT_CRITICAL(&s_mux);
        break;
    default:
        break;
    }
}

static void read_wrap(lv_indev_t *indev, lv_indev_data_t *data)
{
    int64_t t0 = esp_timer_get_time();
    s_orig_read(indev, data);
    int64_t d = esp_timer_get_time() - t0;
    portENTER_CRITICAL(&s_mux);
    s_w.reads++;
    s_w.read_us += d;
    s_w.read_max = MAXV(s_w.read_max, d);
    if (data->state == LV_INDEV_STATE_PRESSED) {
        s_w.pressed++;
    }
    portEXIT_CRITICAL(&s_mux);
}

static void probe(lv_timer_t *t)
{
    (void)t;
    int64_t now = esp_timer_get_time();
    if (s_probe_last) {
        int64_t late = now - s_probe_last - PROBE_MS * 1000;
        portENTER_CRITICAL(&s_mux);
        s_w.late_max = MAXV(s_w.late_max, late);
        if (late > 20000) {
            s_w.late_20++;
        }
        portEXIT_CRITICAL(&s_mux);
    }
    s_probe_last = now;
}

static void log_cpu(void)
{
#if CONFIG_FREERTOS_GENERATE_RUN_TIME_STATS && CONFIG_FREERTOS_USE_TRACE_FACILITY
    static TaskHandle_t prev_h[MAX_TASKS];
    static uint32_t prev_rt[MAX_TASKS];
    static int prev_n;
    static uint32_t prev_total;
    static TaskStatus_t st[MAX_TASKS];
    uint32_t total = 0;
    int n = (int)uxTaskGetSystemState(st, MAX_TASKS, &total);
    if (prev_total && total != prev_total) {
        uint32_t dt = total - prev_total;
        char line[400];
        int len = snprintf(line, sizeof(line), "cpu (%% of one core):");
        for (int i = 0; i < n; i++) {
            uint32_t before = 0;
            for (int j = 0; j < prev_n; j++) {
                if (prev_h[j] == st[i].xHandle) {
                    before = prev_rt[j];
                    break;
                }
            }
            uint32_t pct = (uint32_t)(((uint64_t)(st[i].ulRunTimeCounter - before) * 100) / dt);
            bool idle = strncmp(st[i].pcTaskName, "IDLE", 4) == 0;
            if ((pct >= 2 || idle) && len < (int)sizeof(line) - 40) {
#if CONFIG_FREERTOS_VTASKLIST_INCLUDE_COREID
                int core = st[i].xCoreID;
#else
                int core = -9;
#endif
                len += snprintf(line + len, sizeof(line) - len, " %s %u%% p%u c%d |", st[i].pcTaskName,
                                (unsigned)pct, (unsigned)st[i].uxCurrentPriority, core > 1 ? -1 : core);
            }
        }
        ESP_LOGI(TAG, "%s", line);
    }
    prev_n = n;
    prev_total = total;
    for (int i = 0; i < n; i++) {
        prev_h[i] = st[i].xHandle;
        prev_rt[i] = st[i].ulRunTimeCounter;
    }
#endif
}

static void report_task(void *arg)
{
    (void)arg;
    uint32_t irq0 = 0, rd0 = 0, err0 = 0;
    disp_pipe_stats_t p0 = {0};
    for (int tick = 1;; tick++) {
        vTaskDelay(pdMS_TO_TICKS(1000));
        win_t w;
        portENTER_CRITICAL(&s_mux);
        w = s_w;
        memset(&s_w, 0, sizeof(s_w));
        portEXIT_CRITICAL(&s_mux);
        uint32_t irq, rd, err;
        touch_get_stats(&irq, &rd, &err);
        if (irq != irq0 || rd != rd0 || err != err0) {
            ESP_LOGI(TAG, "tp: %u irq, %u i2c reads, %u errors", (unsigned)(irq - irq0), (unsigned)(rd - rd0),
                     (unsigned)(err - err0));
        }
        irq0 = irq;
        rd0 = rd;
        err0 = err;
        disp_pipe_stats_t p;
        disp_pipe_get_stats(&p);
        if (p.frames != p0.frames) {
            ESP_LOGI(TAG, "pipe: %u frames shown, %u vsyncs, %u kpx repaired in %u ms, %u ms waiting for a buffer",
                     (unsigned)(p.frames - p0.frames), (unsigned)(p.vsyncs - p0.vsyncs),
                     (unsigned)(p.repair_kpx - p0.repair_kpx), (unsigned)((p.repair_us - p0.repair_us) / 1000),
                     (unsigned)(p.vwait_ms - p0.vwait_ms));
        }
        p0 = p;
        if (w.frames || w.pressed) {
            unsigned f = w.frames ? w.frames : 1;
            ESP_LOGI(TAG,
                     "ui: %u frames %.1f Mpx | refr avg %.1f max %.1f | render avg %.1f max %.1f | flush avg %.1f "
                     "max %.1f | wait avg %.1f max %.1f ms | touch %u reads avg %.2f max %.2f ms, %u pressed | "
                     "timer late max %.1f ms, %u >20 ms",
                     (unsigned)w.frames, w.px / 1e6, w.refr_us / 1000.0 / f, w.refr_max / 1000.0,
                     w.render_us / 1000.0 / f, w.render_max / 1000.0, w.flush_us / 1000.0 / f, w.flush_max / 1000.0,
                     w.wait_us / 1000.0 / f, w.wait_max / 1000.0, (unsigned)w.reads,
                     w.reads ? w.read_us / 1000.0 / w.reads : 0.0, w.read_max / 1000.0, (unsigned)w.pressed,
                     w.late_max / 1000.0, (unsigned)w.late_20);
        }
        if (tick % 2 == 0) {
            log_cpu();
        }
    }
}

void perf_start(lv_display_t *disp, lv_indev_t *touch)
{
    lv_display_add_event_cb(disp, disp_ev, LV_EVENT_ALL, NULL);
    if (touch) {
        s_orig_read = lv_indev_get_read_cb(touch);
        lv_indev_set_read_cb(touch, read_wrap);
    }
    lv_timer_create(probe, PROBE_MS, NULL);
    xTaskCreate(report_task, "perf", 4096, NULL, 2, NULL);
    ESP_LOGI(TAG, "UI performance trace on");
}

#endif
