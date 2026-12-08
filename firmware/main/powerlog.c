#include "powerlog.h"

#include <errno.h>
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>

#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

#include "power.h"
#include "sdcard.h"

static const char *TAG = "powerlog";

#define DIR SDCARD_MOUNT "/power"
#define HEADER "time,uptime_s,volts,milliamps,chg_stat\n"

// Each row is opened, appended and closed: a pulled card or a power cut loses
// at most the row being written, and FAT's directory entry stays current.
static bool append_row(const char *path, const char *row)
{
    struct stat st;
    bool fresh = stat(path, &st) != 0;
    FILE *f = fopen(path, "a");
    if (!f) {
        ESP_LOGW(TAG, "open %s: %s", path, strerror(errno));
        return false;
    }
    bool ok = (!fresh || fputs(HEADER, f) >= 0) && fputs(row, f) >= 0;
    ok = (fclose(f) == 0) && ok;
    if (!ok) {
        ESP_LOGW(TAG, "write %s failed", path);
    }
    return ok;
}

// Card lock held. cur is the file last written; a new name means a new day
// (or the first row), so the directory is made and the change logged.
static bool log_row(const char *path, char *cur, size_t cur_len, const char *row)
{
    if (strcmp(path, cur) != 0) {
        if (mkdir(DIR, 0775) != 0 && errno != EEXIST) {
            ESP_LOGW(TAG, "mkdir %s: %s", DIR, strerror(errno));
            return false;
        }
        strlcpy(cur, path, cur_len);
        ESP_LOGI(TAG, "logging to %s every %d s", cur, POWERLOG_PERIOD_S);
    }
    return append_row(path, row);
}

static void task(void *arg)
{
    (void)arg;
    char path[48], cur[48] = "", row[96];
    unsigned rows = 0;
    TickType_t wake = xTaskGetTickCount();
    for (;;) {
        vTaskDelayUntil(&wake, pdMS_TO_TICKS(POWERLOG_PERIOD_S * 1000));
        float v, a;
        char chg;
        if (!power_get(&v, &a, &chg)) {
            continue;
        }
        time_t now = time(NULL);
        struct tm lt;
        localtime_r(&now, &lt);
        bool clock_ok = now >= APP_BUILD_EPOCH;
        char ts[24] = "";
        if (clock_ok) {
            strftime(path, sizeof(path), DIR "/%Y-%m-%d.csv", &lt);
            strftime(ts, sizeof(ts), "%Y-%m-%d %H:%M:%S", &lt);
        } else {
            snprintf(path, sizeof(path), DIR "/no-clock.csv");
        }
        snprintf(row, sizeof(row), "%s,%lld,%.3f,%.1f,%c\n", ts,
                 (long long)(esp_timer_get_time() / 1000000), v, a * 1000, chg ? chg : '?');

        sdcard_lock();
        sdcard_info_t sd;
        sdcard_get(&sd);
        if (!sd.mounted || sd.error) {
            cur[0] = '\0'; // name the file again after a remount
        } else if (log_row(path, cur, sizeof(cur), row)) {
            if (++rows % 6 == 0) {
                sdcard_refresh(); // free space, once a minute
            }
        } else {
            sdcard_note_error();
            cur[0] = '\0';
        }
        sdcard_unlock();
    }
}

void powerlog_start(void)
{
    xTaskCreate(task, "powerlog", 6144, NULL, 2, NULL);
}
