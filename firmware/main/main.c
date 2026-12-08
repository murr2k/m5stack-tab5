// Wi-Fi through the ESP32-C6 (saved networks, on-screen picker), NTP time
// sync, RX8130 RTC, battery charging, a status screen (ui.c) and a tailnet
// node (tailnet.c). Logs go to the USB-C console.

#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/time.h>
#include <time.h>

#include "bsp/m5stack_tab5.h"
#include "esp_chip_info.h"
#include "esp_heap_caps.h"
#include "esp_hosted.h"
#include "esp_idf_version.h"
#include "esp_io_expander.h"
#include "esp_log.h"
#include "esp_mac.h"
#include "esp_netif_sntp.h"
#include "esp_system.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "nvs_flash.h"
#include "soc/hp_system_reg.h"

#include "console.h"
#include "devname.h"
#include "fwupdate.h"
#include "imu.h"
#include "lan_probe.h"
#include "power.h"
#include "powerlog.h"
#include "rtc_rx8130.h"
#include "sdcard.h"
#include "status.h"
#include "tailnet.h"
#include "ui.h"
#include "wifi_sta.h"
#include "wifi_store.h"

// Optional build-time settings (main/secrets.h.example). Wi-Fi networks are
// not among them: they are added on the screen and saved in NVS. Nor is the
// tailnet auth key: an older secrets.h may still define TS_AUTH_KEY, which is
// never used, so it stays out of the image (console.c, tailnet-key).
// TAB5_NO_SECRETS: firmware/CMakeLists.txt, -DTAB5_SECRETS=OFF.
#if !defined(TAB5_NO_SECRETS) && __has_include("secrets.h")
#include "secrets.h"
#endif
#ifndef LAN_PROBE_SSID
#define LAN_PROBE_SSID ""
#endif
#ifndef LAN_PROBE_TARGETS
#define LAN_PROBE_TARGETS ""
#endif

static const char *TAG = "app";

// Expander 0x43 P0 drives the RF switch: 1 = external MMCX, 0 = internal antenna.
#define ANTENNA_SEL_PIN IO_EXPANDER_PIN_NUM_0

static bool s_rtc_ok;
static uint32_t s_iso_gen; // connection the isolation result belongs to

// IDF v5.5.5 and later power the ECC accelerator's memory down after every
// use (HP_SYSTEM_ECC_PD_CTRL_REG: MEM_PD set, FORCE_PU cleared), and the
// register survives the USB-UART reset that follows flashing. Earlier IDF
// never powers it up (ecc_ll_power_up() is empty), so this image, flashed
// over a newer one without a power cycle, would run the ECC unpowered: every
// hardware ECDSA verify fails (TLS "ECP - The signature is not valid").
// Restore the power-on default before any crypto runs.
static void ecc_mem_power_restore(void)
{
#if ESP_IDF_VERSION < ESP_IDF_VERSION_VAL(5, 5, 5)
    uint32_t v = REG_READ(HP_SYSTEM_ECC_PD_CTRL_REG);
    if (v != HP_SYSTEM_ECC_MEM_FORCE_PU) {
        REG_WRITE(HP_SYSTEM_ECC_PD_CTRL_REG, HP_SYSTEM_ECC_MEM_FORCE_PU);
        ESP_LOGW(TAG, "ECC memory power control was 0x%" PRIx32 " (left by a newer IDF image); restored", v);
    }
#endif
}

// struct tm (UTC) -> time_t without touching TZ (newlib has no timegm).
static time_t tm_to_utc(const struct tm *t)
{
    int y = t->tm_year + 1900, m = t->tm_mon + 1;
    y -= m <= 2;
    const int era = (y >= 0 ? y : y - 399) / 400;
    const unsigned yoe = (unsigned)(y - era * 400);
    const unsigned doy = (153 * (m + (m > 2 ? -3 : 9)) + 2) / 5 + t->tm_mday - 1;
    const unsigned doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;
    const long long days = (long long)era * 146097 + doe - 719468;
    return (time_t)(days * 86400 + t->tm_hour * 3600 + t->tm_min * 60 + t->tm_sec);
}

static void log_time(const char *label, time_t t)
{
    struct tm lt;
    char buf[48];
    localtime_r(&t, &lt);
    strftime(buf, sizeof(buf), "%Y-%m-%d %H:%M:%S %Z", &lt);
    ESP_LOGI(TAG, "%s %s", label, buf);
}

static void board_init(void)
{
    ESP_ERROR_CHECK(bsp_i2c_init());

    // Internal antenna: nothing is connected to the MMCX ports. The expander
    // driver resets every pin to high-Z: an output drives only once its mode
    // is set to push-pull (see power_init).
    esp_io_expander_handle_t io43 = bsp_io_expander_init();
    ESP_ERROR_CHECK(io43 ? ESP_OK : ESP_FAIL);
    ESP_ERROR_CHECK(esp_io_expander_set_dir(io43, ANTENNA_SEL_PIN, IO_EXPANDER_OUTPUT));
    ESP_ERROR_CHECK(esp_io_expander_set_level(io43, ANTENNA_SEL_PIN, 0));
    ESP_ERROR_CHECK(esp_io_expander_set_output_mode(io43, ANTENNA_SEL_PIN, IO_EXPANDER_OUTPUT_MODE_PUSH_PULL));

    // Battery charging: the IP2326 only charges once CHG_EN is driven high.
    // Not fatal: a failure here must not stop the rest of the boot.
    if (power_init(bsp_i2c_get_handle()) != ESP_OK) {
        ESP_LOGE(TAG, "charger enable failed; battery will NOT charge");
    }

    // Power the C6 (expander 0x44 P0 -> LPW5209 load switch). Must happen
    // before esp_wifi_init(), which resets the C6 and inits SDIO only once.
    ESP_ERROR_CHECK(bsp_feature_enable(BSP_FEATURE_WIFI, true));
    ESP_LOGI(TAG, "C6 powered, internal antenna selected");
}

static void rtc_restore(void)
{
    if (rx8130_init(bsp_i2c_get_handle()) != ESP_OK) {
        ESP_LOGE(TAG, "RTC not responding");
        return;
    }
    s_rtc_ok = true;
    status_lock()->rtc_ok = true;
    status_unlock();

    struct tm utc;
    bool valid = false;
    if (rx8130_get_utc(&utc, &valid) != ESP_OK) {
        return;
    }
    struct timeval tv = {.tv_sec = tm_to_utc(&utc)};
    if (!valid || tv.tv_sec < APP_BUILD_EPOCH) {
        ESP_LOGW(TAG, "RTC time %s (%04d-%02d-%02d %02d:%02d:%02d UTC), waiting for NTP",
                 valid ? "older than this build" : "invalid", utc.tm_year + 1900, utc.tm_mon + 1, utc.tm_mday,
                 utc.tm_hour, utc.tm_min, utc.tm_sec);
        return;
    }
    settimeofday(&tv, NULL);
    status_lock()->rtc_restored = true;
    status_unlock();
    log_time("system clock set from RTC:", tv.tv_sec);
}

// Runs on every SNTP sync (first one and the periodic re-syncs).
static void on_ntp_sync(struct timeval *tv)
{
    log_time("NTP sync:", tv->tv_sec);
    app_status_t *st = status_lock();
    st->ntp_synced = true;
    st->last_ntp = tv->tv_sec;
    status_unlock();
    if (!s_rtc_ok) {
        return;
    }
    struct tm utc;
    gmtime_r(&tv->tv_sec, &utc);
    if (rx8130_set_utc(&utc) == ESP_OK) {
        ESP_LOGI(TAG, "RTC updated");
    } else {
        ESP_LOGE(TAG, "RTC write failed");
    }
}

static void log_c6_version(void)
{
    esp_hosted_coprocessor_fwver_t v = {0};
    if (esp_hosted_get_coprocessor_fwversion(&v) == ESP_OK) {
        ESP_LOGI(TAG, "C6 ESP-Hosted firmware %lu.%lu.%lu", (unsigned long)v.major1, (unsigned long)v.minor1,
                 (unsigned long)v.patch1);
        app_status_t *st = status_lock();
        snprintf(st->c6_fw, sizeof(st->c6_fw), "%lu.%lu.%lu", (unsigned long)v.major1, (unsigned long)v.minor1,
                 (unsigned long)v.patch1);
        status_unlock();
    } else {
        ESP_LOGW(TAG, "C6 firmware version not available");
    }
}

static void log_rtc_vs_system(void)
{
    if (!s_rtc_ok) {
        return;
    }
    struct tm utc;
    bool valid;
    if (rx8130_get_utc(&utc, &valid) == ESP_OK && valid) {
        time_t rtc = tm_to_utc(&utc), now = time(NULL);
        ESP_LOGI(TAG, "RTC - system = %+lld s", (long long)(rtc - now));
    }
}

// The probe targets are hosts on the home LAN, so the test only means
// something on that network (LAN_PROBE_SSID). Runs once per (re)connect.
static void isolation_check(void)
{
    s_iso_gen = wifi_sta_conn_gen();
    char ssid[33];
    wifi_sta_current_ssid(ssid, sizeof(ssid));
    app_status_t *st;
    if (!LAN_PROBE_TARGETS[0] || !LAN_PROBE_SSID[0] || strcmp(ssid, LAN_PROBE_SSID) != 0) {
        st = status_lock();
        st->iso = ISO_NA;
        status_unlock();
        ESP_LOGI(TAG, "isolation test skipped: \"%s\" is not the home network", ssid);
        return;
    }
    st = status_lock();
    st->iso = ISO_NOT_RUN;
    status_unlock();
    int blocked = 0, total = 0;
    bool isolated = lan_probe_run(LAN_PROBE_TARGETS, &blocked, &total);
    st = status_lock();
    st->iso = isolated ? ISO_PASS : ISO_FAIL;
    st->iso_blocked = blocked;
    st->iso_total = total;
    status_unlock();
}

void app_main(void)
{
    ecc_mem_power_restore();
    esp_chip_info_t chip;
    esp_chip_info(&chip);
    ESP_LOGI(TAG, "Tab5: ESP32-P4 rev v%d.%d, %d cores", chip.revision / 100, chip.revision % 100,
             chip.cores);

    setenv("TZ", CONFIG_APP_TZ, 1);
    tzset();
    status_init();

    board_init();
    rtc_restore();

    esp_err_t err = nvs_flash_init();
    if (err == ESP_ERR_NVS_NO_FREE_PAGES || err == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        ESP_ERROR_CHECK(nvs_flash_erase());
        err = nvs_flash_init();
    }
    ESP_ERROR_CHECK(err);
    devname_load(); // before the screen (title) and Wi-Fi (DHCP hostname)
    wifi_store_load();
    console_start(); // tailnet key and SD card transfers over USB

    // Screen up before Wi-Fi so the connect phase is visible. Not fatal.
    // A new image from the SD picker confirms itself only with the screen up,
    // since the picker is how a bad image gets replaced without USB.
    bool ui_ok = ui_start() == ESP_OK;
    if (!ui_ok) {
        ESP_LOGE(TAG, "status screen failed; continuing headless");
    }
    fw_confirm_later(ui_ok ? 30000 : 0);
    if (imu_init() != ESP_OK) {
        ESP_LOGW(TAG, "IMU unavailable; the maze game will not respond to tilt");
    }
    // Slot 0 of the SDMMC controller esp_hosted already created for the C6
    // (slot 1); IDF 6.1 hands the existing controller back. No card is not
    // an error.
    sdcard_mount();
    powerlog_start();
    ESP_ERROR_CHECK(wifi_sta_start());
    log_c6_version();

    if (!wifi_sta_wait_ip(pdMS_TO_TICKS(30000))) {
        ESP_LOGW(TAG, "no IP after 30 s; still trying (tap the Wi-Fi tile to choose a network)");
        wifi_sta_wait_ip(portMAX_DELAY);
    }
    wifi_sta_poll(true);
    power_log();
    isolation_check();

    esp_sntp_config_t sntp = ESP_NETIF_SNTP_DEFAULT_CONFIG_MULTIPLE(
        2, ESP_SNTP_SERVER_LIST(CONFIG_APP_NTP_SERVER1, CONFIG_APP_NTP_SERVER2));
    sntp.sync_cb = on_ntp_sync;
    ESP_ERROR_CHECK(esp_netif_sntp_init(&sntp));
    if (esp_netif_sntp_sync_wait(pdMS_TO_TICKS(30000)) != ESP_OK) {
        ESP_LOGW(TAG, "no NTP sync within 30 s (DNS or UDP 123 blocked?), will keep trying");
    }

    // After NTP (or the RTC): MicroLink verifies TLS certificates by date.
    tailnet_start(devname_active());

    // Poll the AP every 5 s for the screen (RSSI), log everything every 60 s.
    for (int i = 1;; i++) {
        vTaskDelay(pdMS_TO_TICKS(5000));
        bool log = i % 12 == 0;
        if (wifi_sta_is_connected()) {
            wifi_sta_poll(log);
            if (wifi_sta_conn_gen() != s_iso_gen) {
                isolation_check(); // new connection, possibly another network
            }
        }
        if (!log) {
            continue;
        }
        log_time("local time:", time(NULL));
        log_rtc_vs_system();
        power_log();
        ESP_LOGI(TAG, "heap: internal free %u (min %u, largest block %u), PSRAM free %u (min %u, largest %u)",
                 (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL),
                 (unsigned)heap_caps_get_minimum_free_size(MALLOC_CAP_INTERNAL),
                 (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL),
                 (unsigned)heap_caps_get_free_size(MALLOC_CAP_SPIRAM),
                 (unsigned)heap_caps_get_minimum_free_size(MALLOC_CAP_SPIRAM),
                 (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_SPIRAM));
    }
}
