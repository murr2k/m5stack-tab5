#include "energy.h"

#include <math.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "cJSON.h"
#include "esp_heap_caps.h"
#include "esp_http_client.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/idf_additions.h"
#include "freertos/semphr.h"
#include "freertos/task.h"

#include "wifi_sta.h"

static const char *TAG = "energy";

// Public, read-only API of the linknode.com Eagle-200 monitor (source:
// github.com/murr2k/linknode-com). Plain HTTP: no TLS memory or clock needed.
#define BASE_URL "http://linknode-eagle-monitor.fly.dev"

// The meter reports about every 32 s.
#define STATS_PERIOD_MS 30000
#define MIN_GAP_US (5 * 1000000LL)          // ignore show/hide bursts
#define SERIES_PERIOD_US (5 * 60 * 1000000LL)
#define BODY_CAP (64 * 1024)                // the 24 h dashboard is about 25 KB

static SemaphoreHandle_t s_mx;
static TaskHandle_t s_task;
static volatile bool s_active;
static uint32_t s_seq; // under s_mx, as is s_data
static energy_data_t s_data;

// ---- small helpers -------------------------------------------------------

// The 24 h dashboard parses to a few thousand cJSON nodes; keep them out of
// internal RAM (MicroLink installs the same kind of hook when it starts).
static void *json_malloc(size_t n)
{
    return heap_caps_malloc_prefer(n, 2, MALLOC_CAP_SPIRAM, MALLOC_CAP_DEFAULT);
}

// Days since 1970-01-01 for a proleptic Gregorian date (H. Hinnant).
static int32_t days_from_civil(int y, int m, int d)
{
    y -= m <= 2;
    const int era = (y >= 0 ? y : y - 399) / 400;
    const int yoe = y - era * 400;
    const int doy = (153 * (m + (m > 2 ? -3 : 9)) + 2) / 5 + d - 1;
    const int doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;
    return era * 146097 + doe - 719468;
}

// "2026-12-07T06:09:52.621188+00:00" (or ...Z) to UTC seconds; 0 if malformed.
static time_t parse_iso(const char *s)
{
    int y, mo, d, h, mi, se;
    if (!s || strlen(s) < 19 ||
            sscanf(s, "%4d-%2d-%2dT%2d:%2d:%2d", &y, &mo, &d, &h, &mi, &se) != 6) {
        return 0;
    }
    const char *p = s + 19;
    if (*p == '.') {
        for (p++; *p >= '0' && *p <= '9'; p++) {
        }
    }
    int off = 0;
    if (*p == '+' || *p == '-') {
        int oh, om;
        if (sscanf(p + 1, "%2d:%2d", &oh, &om) != 2) {
            return 0;
        }
        off = (oh * 60 + om) * 60 * (*p == '-' ? -1 : 1);
    } else if (*p != 'Z') {
        return 0;
    }
    return (time_t)days_from_civil(y, mo, d) * 86400 + h * 3600 + mi * 60 + se - off;
}

// Calendar day of an ISO date, as days since 1970; -1 if malformed. Billing
// dates are taken as written, not converted to local time.
static int32_t iso_day(const char *s)
{
    int y, mo, d;
    if (!s || sscanf(s, "%4d-%2d-%2d", &y, &mo, &d) != 3) {
        return -1;
    }
    return days_from_civil(y, mo, d);
}

// Item at a dot-separated path of object keys, or NULL.
static const cJSON *item(const cJSON *o, const char *path)
{
    char key[32];
    while (o && *path) {
        const char *dot = strchr(path, '.');
        size_t n = dot ? (size_t)(dot - path) : strlen(path);
        if (n >= sizeof key) {
            return NULL;
        }
        memcpy(key, path, n);
        key[n] = '\0';
        o = cJSON_GetObjectItemCaseSensitive(o, key);
        path += n + (dot ? 1 : 0);
    }
    return o;
}

static double num(const cJSON *o, const char *path)
{
    const cJSON *i = item(o, path);
    return cJSON_IsNumber(i) ? i->valuedouble : NAN;
}

static const char *str(const cJSON *o, const char *path)
{
    const cJSON *i = item(o, path);
    return cJSON_IsString(i) ? i->valuestring : NULL;
}

static void set_err(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
static void set_err(const char *fmt, ...)
{
    char e[sizeof s_data.err];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(e, sizeof e, fmt, ap);
    va_end(ap);
    xSemaphoreTake(s_mx, portMAX_DELAY);
    if (strcmp(s_data.err, e) != 0) {
        strcpy(s_data.err, e);
        s_seq++;
    }
    xSemaphoreGive(s_mx);
}

// GET into buf (NUL-terminated). Returns the body length, or -1 after
// set_err().
static int http_get(const char *path, char *buf)
{
    char url[128];
    snprintf(url, sizeof url, "%s%s", BASE_URL, path);
    esp_http_client_config_t cfg = {
        .url = url,
        .timeout_ms = 10000,
        .addr_type = HTTP_ADDR_TYPE_INET, // the Wi-Fi link has no global IPv6
        .user_agent = "m5stack-tab5",
        .keep_alive_enable = false,
    };
    esp_http_client_handle_t c = esp_http_client_init(&cfg);
    if (!c) {
        set_err("No memory");
        return -1;
    }
    int n = -1;
    esp_err_t err = esp_http_client_open(c, 0);
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "GET %s: %s", path, esp_err_to_name(err));
        set_err("Server unreachable");
    } else if (esp_http_client_fetch_headers(c) < 0) {
        set_err("No response");
    } else {
        int status = esp_http_client_get_status_code(c);
        int r = esp_http_client_read_response(c, buf, BODY_CAP - 1);
        if (status != 200) {
            ESP_LOGW(TAG, "GET %s: HTTP %d", path, status);
            set_err("HTTP %d", status);
        } else if (r < 0 || !esp_http_client_is_complete_data_received(c)) {
            ESP_LOGW(TAG, "GET %s: body cut off after %d bytes", path, r);
            set_err(r < BODY_CAP - 1 ? "Connection dropped" : "Reply too large");
        } else {
            buf[r] = '\0';
            n = r;
        }
    }
    esp_http_client_close(c);
    esp_http_client_cleanup(c);
    return n;
}

// ---- fetches ------------------------------------------------------------

static bool fetch_stats(char *buf)
{
    int n = http_get("/api/stats", buf);
    if (n < 0) {
        return false;
    }
    cJSON *j = cJSON_ParseWithLength(buf, n);
    double p = num(j, "current_power");
    if (!j || isnan(p)) {
        cJSON_Delete(j);
        ESP_LOGW(TAG, "stats: unexpected reply (%d bytes)", n);
        set_err("Unexpected data");
        return false;
    }
    // A few dozen key lookups: cheap enough to do under the lock.
    xSemaphoreTake(s_mx, portMAX_DELAY);
    energy_data_t *d = &s_data;
    bool first = !d->have_stats || d->err[0];
    d->have_stats = true;
    d->power_w = p;
    d->reading_time = parse_iso(str(j, "last_update"));
    d->avg_24h_w = num(j, "avg_24h");
    d->min_24h_w = num(j, "min_24h");
    d->max_24h_w = num(j, "max_24h");
    d->cost_24h = num(j, "cost_24h");
    d->rate_kwh = num(j, "price_per_kwh");
    d->reads_rx = (int)num(j, "reads_24h.received");
    d->reads_exp = (int)num(j, "reads_24h.expected");
    d->bp_kwh = num(j, "billing_period.energy_kwh");
    d->bp_cost = num(j, "billing_period.tiered_cost.total_cost");
    d->bp_projected = num(j, "billing_period.trend.projected_total");
    d->bp_day = (int)num(j, "billing_period.days");
    d->bp_days = (int)num(j, "billing_period.cycle_days");
    d->bp_first = iso_day(str(j, "billing_period.start"));
    int32_t next = iso_day(str(j, "billing_period.next_start"));
    d->bp_last = next < 0 ? -1 : next - 1;
    d->err[0] = '\0';
    time_t reading = d->reading_time;
    s_seq++;
    xSemaphoreGive(s_mx);
    cJSON_Delete(j);
    if (first) {
        ESP_LOGI(TAG, "stats: %d bytes, %.0f W, reading %lld s old", n, p,
                 reading ? (long long)(time(NULL) - reading) : -1LL);
    }
    return true;
}

static bool fetch_series(char *buf)
{
    int n = http_get("/api/dashboard?range=24h", buf);
    if (n < 0) {
        return false;
    }
    cJSON *j = cJSON_ParseWithLength(buf, n);
    double start = num(j, "start"), end = num(j, "end");
    const cJSON *ser = item(j, "series");
    if (!j || isnan(start) || isnan(end) || end <= start || !cJSON_IsArray(ser)) {
        cJSON_Delete(j);
        ESP_LOGW(TAG, "dashboard: unexpected reply (%d bytes)", n);
        set_err("Unexpected data");
        return false;
    }
    // Series entries are [t_ms, mean, min, max] per bucket (120 s); two
    // buckets go into each chart point.
    static float sum[ENERGY_PTS];
    static int cnt[ENERGY_PTS];
    static int32_t mx[ENERGY_PTS];
    memset(sum, 0, sizeof sum);
    memset(cnt, 0, sizeof cnt);
    const double slot = (end - start) / ENERGY_PTS;
    int used = 0, total = 0;
    const cJSON *e;
    cJSON_ArrayForEach(e, ser) {
        total++;
        if (cJSON_GetArraySize(e) < 4) {
            continue;
        }
        const cJSON *t = cJSON_GetArrayItem(e, 0);
        const cJSON *mean = cJSON_GetArrayItem(e, 1), *max = cJSON_GetArrayItem(e, 3);
        if (!cJSON_IsNumber(t) || !cJSON_IsNumber(mean) || !cJSON_IsNumber(max)) {
            continue;
        }
        int i = (int)floor((t->valuedouble - start) / slot);
        if (i < 0 || i >= ENERGY_PTS) {
            continue;
        }
        int32_t m = (int32_t)lround(max->valuedouble);
        if (cnt[i] == 0 || m > mx[i]) {
            mx[i] = m;
        }
        sum[i] += (float)mean->valuedouble;
        cnt[i]++;
        used++;
    }
    cJSON_Delete(j);

    xSemaphoreTake(s_mx, portMAX_DELAY);
    for (int i = 0; i < ENERGY_PTS; i++) {
        s_data.mean_w[i] = cnt[i] ? (int32_t)lroundf(sum[i] / cnt[i]) : ENERGY_GAP;
        s_data.max_w[i] = cnt[i] ? mx[i] : ENERGY_GAP;
    }
    s_data.have_series = true;
    s_data.series_seq++;
    s_seq++;
    xSemaphoreGive(s_mx);
    ESP_LOGI(TAG, "dashboard: %d bytes, %d of %d buckets charted", n, used, total);
    return true;
}

static void task(void *arg)
{
    char *buf = arg;
    cJSON_Hooks hooks = {.malloc_fn = json_malloc, .free_fn = free};
    cJSON_InitHooks(&hooks);
    int64_t last_us = 0, series_us = 0;
    bool series_ok = false, logged_stack = false;
    for (;;) {
        if (!s_active) {
            ulTaskNotifyTake(pdTRUE, portMAX_DELAY);
            continue;
        }
        int64_t now = esp_timer_get_time();
        if (last_us && now - last_us < MIN_GAP_US) {
            ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS((MIN_GAP_US - (now - last_us)) / 1000 + 1));
            continue;
        }
        last_us = now;
        if (!wifi_sta_is_connected()) {
            set_err("No Wi-Fi");
        } else if (fetch_stats(buf) &&
                   (!series_ok || now - series_us >= SERIES_PERIOD_US)) {
            series_ok = fetch_series(buf);
            if (series_ok) {
                series_us = now;
            }
            if (!logged_stack) {
                logged_stack = true;
                ESP_LOGI(TAG, "task stack: %u bytes never used",
                         (unsigned)uxTaskGetStackHighWaterMark(NULL));
            }
        }
        ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(STATS_PERIOD_MS));
    }
}

void energy_set_active(bool on)
{
    if (!s_task) {
        if (!on) {
            return;
        }
        if (!s_mx) {
            s_mx = xSemaphoreCreateMutex();
            for (int i = 0; i < ENERGY_PTS; i++) {
                s_data.mean_w[i] = s_data.max_w[i] = ENERGY_GAP;
            }
        }
        char *buf = heap_caps_malloc(BODY_CAP, MALLOC_CAP_SPIRAM);
        s_active = true;
        // Stack in PSRAM: this task never touches flash.
        if (!buf || xTaskCreateWithCaps(task, "energy", 8192, buf, 2, &s_task,
                                        MALLOC_CAP_SPIRAM) != pdPASS) {
            ESP_LOGE(TAG, "fetch task not started");
            free(buf);
            s_task = NULL;
            set_err("No memory");
        }
        return;
    }
    s_active = on;
    if (on) {
        xTaskNotifyGive(s_task);
    }
}

bool energy_get(energy_data_t *out, uint32_t *seq)
{
    if (!s_mx) {
        return false;
    }
    xSemaphoreTake(s_mx, portMAX_DELAY);
    bool changed = *seq != s_seq;
    if (changed) {
        *out = s_data;
        *seq = s_seq;
    }
    xSemaphoreGive(s_mx);
    return changed;
}
