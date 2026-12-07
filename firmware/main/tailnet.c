#include "tailnet.h"

#include <stdio.h>
#include <string.h>
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "microlink.h"
#include "nvs.h"
#include "status.h"

static const char *TAG = "tailnet";

#define NVS_NS "tailnet"
#define NVS_KEY "enabled"

static microlink_t *s_ml;
static microlink_udp_socket_t *s_echo;
static volatile uint32_t s_echo_count;
static TaskHandle_t s_poll;
static volatile bool s_want = true; // the switch
static volatile bool s_loaded;      // s_want read from NVS (or set by the UI)
static volatile bool s_unavailable;
static const char *s_name;

static const char *state_name(microlink_state_t st)
{
    switch (st) {
    case ML_STATE_IDLE: return "Idle";
    case ML_STATE_WIFI_WAIT: return "Waiting for Wi-Fi";
    case ML_STATE_CONNECTING: return "Connecting";
    case ML_STATE_REGISTERING: return "Registering";
    case ML_STATE_CONNECTED: return "Connected";
    case ML_STATE_RECONNECTING: return "Reconnecting";
    case ML_STATE_ERROR: return "Error";
    case ML_STATE_AUTH_FAILED: return "Auth failed";
    case ML_STATE_NEEDS_LOGIN: return "Needs login";
    }
    return "?";
}

static void set_state_text(const char *text)
{
    app_status_t *st = status_lock();
    strlcpy(st->ts_state, text, sizeof(st->ts_state));
    status_unlock();
}

// Runs on a MicroLink task: log only, the poll task updates the status.
static void on_state(microlink_t *ml, microlink_state_t state, void *ctx)
{
    (void)ml;
    (void)ctx;
    if (state == ML_STATE_AUTH_FAILED) {
        ESP_LOGE(TAG, "auth failed: key rejected, expired, revoked, or awaiting approval");
    } else {
        ESP_LOGI(TAG, "state: %s", state_name(state));
    }
}

// Echo every datagram back to its sender (the socket's RX task, 4 KB stack).
static void on_echo(microlink_udp_socket_t *sock, uint32_t src_ip, uint16_t src_port, const uint8_t *data,
                    size_t len, void *user_data)
{
    (void)user_data;
    microlink_udp_send(sock, src_ip, src_port, data, len);
    if (s_echo_count++ == 0) {
        char ip[16];
        microlink_ip_to_str(src_ip, ip);
        ESP_LOGI(TAG, "first echo request from %s:%u (%u bytes)", ip, src_port, (unsigned)len);
    }
}

static void load_setting(void)
{
    if (s_loaded) {
        return;
    }
    nvs_handle_t h;
    uint8_t v = 1;
    if (nvs_open(NVS_NS, NVS_READONLY, &h) == ESP_OK) {
        nvs_get_u8(h, NVS_KEY, &v);
        nvs_close(h);
    }
    s_want = v != 0;
    s_loaded = true;
}

void tailnet_set_enabled(bool on)
{
    s_loaded = true;
    s_want = on;
    nvs_handle_t h;
    esp_err_t err = nvs_open(NVS_NS, NVS_READWRITE, &h);
    if (err == ESP_OK) {
        err = nvs_set_u8(h, NVS_KEY, on ? 1 : 0);
        if (err == ESP_OK) {
            err = nvs_commit(h);
        }
        nvs_close(h);
    }
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "switch not saved: %s", esp_err_to_name(err));
    }
    ESP_LOGI(TAG, "switched %s", on ? "on" : "off");
    if (s_poll) {
        xTaskNotifyGive(s_poll);
    }
}

bool tailnet_enabled(void)
{
    load_setting();
    return s_want;
}

bool tailnet_available(void)
{
    return !s_unavailable;
}

// Status while MicroLink is not running: no address, no peers.
static void publish_idle(const char *state)
{
    app_status_t *st = status_lock();
    strlcpy(st->ts_state, state, sizeof(st->ts_state));
    st->ts_connected = false;
    st->ts_ip[0] = '\0';
    st->ts_peer_count = 0;
    memset(st->ts_peers, 0, sizeof(st->ts_peers));
    st->ts_echo_count = s_echo_count;
    status_unlock();
}

// Brings MicroLink in line with the switch. Returns whether it is running.
// microlink_stop() can block up to CONFIG_ML_STOP_TIMEOUT_MS, so this runs
// here and never in the LVGL task.
static bool apply_switch(bool running)
{
    bool want = s_want;
    if (want == running) {
        return running;
    }
    if (!want) {
        publish_idle("Stopping");
        // The echo socket's PCB is bound to the WireGuard netif, which
        // microlink_stop() frees.
        if (s_echo) {
            microlink_udp_close(s_echo);
            s_echo = NULL;
        }
        esp_err_t err = microlink_stop(s_ml);
        if (err != ESP_OK) {
            ESP_LOGW(TAG, "stop: %s, retrying", esp_err_to_name(err));
            return true;
        }
        publish_idle("Off");
        ESP_LOGI(TAG, "off");
        return false;
    }
    publish_idle("Starting");
    esp_err_t err = microlink_start(s_ml);
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "microlink_start: %s, retrying in 5 s", esp_err_to_name(err));
        publish_idle("Start failed");
        vTaskDelay(pdMS_TO_TICKS(5000));
        return false;
    }
    ESP_LOGI(TAG, "starting as \"%s\"", s_name);
    return true;
}

static void poll_task(void *arg)
{
    (void)arg;
    microlink_state_t last = ML_STATE_IDLE;
    bool running = false, logged_stack = false;
    for (;;) {
        bool was = running;
        running = apply_switch(running);
        if (!running) {
            if (!s_want) {
                publish_idle("Off");
            }
            last = ML_STATE_IDLE;
            ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(1000));
            continue;
        }
        if (!was && !logged_stack) {
            logged_stack = true;
            ESP_LOGI(TAG, "poll task stack: %u bytes never used",
                     (unsigned)uxTaskGetStackHighWaterMark(NULL));
        }
        microlink_state_t ms = microlink_get_state(s_ml);
        bool connected = ms == ML_STATE_CONNECTED;

        if (connected && !s_echo) {
            s_echo = microlink_udp_create(s_ml, TAILNET_ECHO_PORT);
            if (s_echo && microlink_udp_set_rx_callback(s_echo, on_echo, NULL) == ESP_OK) {
                ESP_LOGI(TAG, "UDP echo listening on port %d", TAILNET_ECHO_PORT);
            }
        }

        app_status_t snap = {0};
        uint32_t ip = microlink_get_vpn_ip(s_ml);
        if (ip) {
            microlink_ip_to_str(ip, snap.ts_ip);
        }
        int n = microlink_get_peer_count(s_ml);
        int shown = 0;
        for (int i = 0; i < n && shown < 3; i++) {
            microlink_peer_info_t pi;
            if (microlink_get_peer_info(s_ml, i, &pi) == ESP_OK) {
                // Hostname only: MicroLink reports the MagicDNS name (host.tailnet.ts.net).
                strlcpy(snap.ts_peers[shown].name, pi.hostname, sizeof(snap.ts_peers[shown].name));
                char *dot = strchr(snap.ts_peers[shown].name, '.');
                if (dot) {
                    *dot = '\0';
                }
                snap.ts_peers[shown].online = pi.online;
                snap.ts_peers[shown].direct = pi.direct_path;
                shown++;
            }
        }

        app_status_t *st = status_lock();
        strlcpy(st->ts_state, state_name(ms), sizeof(st->ts_state));
        st->ts_connected = connected;
        memcpy(st->ts_ip, snap.ts_ip, sizeof(st->ts_ip));
        st->ts_peer_count = n;
        memcpy(st->ts_peers, snap.ts_peers, sizeof(st->ts_peers));
        st->ts_echo_count = s_echo_count;
        status_unlock();

        if (ms != last && ms == ML_STATE_CONNECTED) {
            ESP_LOGI(TAG, "connected as %s, %d peer(s)", snap.ts_ip, n);
            for (int i = 0; i < shown; i++) {
                ESP_LOGI(TAG, "  peer %s: %s, %s", snap.ts_peers[i].name,
                         snap.ts_peers[i].online ? "online" : "offline",
                         snap.ts_peers[i].direct ? "direct" : "relay/none");
            }
        }
        last = ms;
        ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(1000));
    }
}

esp_err_t tailnet_start(const char *auth_key, const char *device_name)
{
    load_setting();
    if (!auth_key || !auth_key[0]) {
        ESP_LOGW(TAG, "no auth key configured (TS_AUTH_KEY in secrets.h); tailnet off");
        s_unavailable = true;
        set_state_text("No auth key");
        return ESP_ERR_INVALID_STATE;
    }
    microlink_config_t cfg = {
        .auth_key = auth_key,
        .device_name = device_name,
    };
    s_ml = microlink_init(&cfg);
    if (!s_ml) {
        ESP_LOGE(TAG, "microlink_init failed");
        s_unavailable = true;
        set_state_text("Init failed");
        return ESP_FAIL;
    }
    microlink_set_state_callback(s_ml, on_state, NULL);
    s_name = device_name;
    // The poll task starts MicroLink when the switch is on, and stops and
    // restarts it as the switch changes.
    set_state_text(s_want ? "Starting" : "Off");
    if (xTaskCreate(poll_task, "tailnet_poll", 6144, NULL, 3, &s_poll) != pdPASS) {
        ESP_LOGE(TAG, "poll task not started");
        s_unavailable = true;
        set_state_text("Start failed");
        return ESP_FAIL;
    }
    if (!s_want) {
        ESP_LOGI(TAG, "switched off on screen; not joining");
    }
    return ESP_OK;
}
