#include "tailnet.h"

#include <stdio.h>
#include <string.h>
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "microlink.h"
#include "status.h"

static const char *TAG = "tailnet";

static microlink_t *s_ml;
static microlink_udp_socket_t *s_echo;
static volatile uint32_t s_echo_count;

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

static void poll_task(void *arg)
{
    (void)arg;
    microlink_state_t last = ML_STATE_IDLE;
    for (;;) {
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
        vTaskDelay(pdMS_TO_TICKS(1000));
    }
}

esp_err_t tailnet_start(const char *auth_key, const char *device_name)
{
    if (!auth_key || !auth_key[0]) {
        ESP_LOGW(TAG, "no auth key configured (TS_AUTH_KEY in secrets.h); tailnet off");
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
        set_state_text("Init failed");
        return ESP_FAIL;
    }
    microlink_set_state_callback(s_ml, on_state, NULL);
    esp_err_t err = microlink_start(s_ml);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "microlink_start: %s", esp_err_to_name(err));
        set_state_text("Start failed");
        return err;
    }
    set_state_text("Connecting");
    xTaskCreate(poll_task, "tailnet_poll", 4096, NULL, 3, NULL);
    ESP_LOGI(TAG, "starting as \"%s\"", device_name);
    return ESP_OK;
}
