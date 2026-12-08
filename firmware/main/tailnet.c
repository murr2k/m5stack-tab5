#include "tailnet.h"

#include <ctype.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>
#include "esp_log.h"
#include "esp_system.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "microlink.h"
#include "nvs.h"
#include "status.h"

static const char *TAG = "tailnet";

#define NVS_NS "tailnet"
#define NVS_KEY "enabled"
#define NVS_AUTH "auth_key"
// MicroLink's own namespace and its WireGuard (node) private key, written at
// its first start (microlink.c).
#define ML_NVS_NS "microlink"
#define ML_NVS_NODE_KEY "wg_private"
#define AUTH_MIN 20
#define AUTH_MAX 127

static microlink_t *s_ml;
static microlink_udp_socket_t *s_echo;
static volatile uint32_t s_echo_count;
static TaskHandle_t s_poll;
static volatile bool s_want = true; // the switch
static volatile bool s_loaded;      // s_want read from NVS (or set by the UI)
static volatile bool s_unavailable;
static volatile bool s_need_key; // control plane asked for a login: stay off
static const char *s_name;
static char s_auth[AUTH_MAX + 1]; // from NVS; MicroLink keeps a pointer to it
static bool s_auth_in_nvs;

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

// --- Auth key: sent over the USB console, kept in NVS until the first join ---

static bool key_chars_ok(const char *s, size_t len)
{
    if (len < AUTH_MIN || len > AUTH_MAX || strncmp(s, "tskey-", 6) != 0) {
        return false;
    }
    for (size_t i = 0; i < len; i++) {
        if (!isalnum((unsigned char)s[i]) && s[i] != '-' && s[i] != '_') {
            return false;
        }
    }
    return true;
}

static esp_err_t store_auth_key(const char *key)
{
    nvs_handle_t h;
    esp_err_t err = nvs_open(NVS_NS, NVS_READWRITE, &h);
    if (err == ESP_OK) {
        err = nvs_set_str(h, NVS_AUTH, key);
        if (err == ESP_OK) {
            err = nvs_commit(h);
        }
        nvs_close(h);
    }
    return err;
}

// One console line without its line end. Only TAILNET_KEY_CMD lines count;
// anything else (typing in a serial monitor) is ignored. The key is never
// logged, and the console does not echo input.
static void handle_line(char *line, size_t len)
{
    static const char cmd[] = TAILNET_KEY_CMD " ";
    const size_t cmd_len = sizeof(cmd) - 1;
    if (len < cmd_len || memcmp(line, cmd, cmd_len) != 0) {
        return;
    }
    char *s = line + cmd_len, *e = line + len;
    while (s < e && isspace((unsigned char)*s)) {
        s++;
    }
    while (e > s && isspace((unsigned char)e[-1])) {
        e--;
    }
    size_t key_len = (size_t)(e - s);
    if (!key_chars_ok(s, key_len)) {
        ESP_LOGE(TAG, "auth key rejected (not tskey-..., %d to %d characters); nothing stored", AUTH_MIN, AUTH_MAX);
        return;
    }
    *e = '\0';
    esp_err_t err = store_auth_key(s);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "auth key not stored: %s", esp_err_to_name(err));
        return;
    }
    // tailnet_start() read NVS once at boot.
    ESP_LOGI(TAG, "auth key (%u characters) stored; restarting to join", (unsigned)key_len);
    memset(line, 0, len);
    vTaskDelay(pdMS_TO_TICKS(500)); // let the reply reach the host
    esp_restart();
}

// Polls stdin. Without the USB-Serial-JTAG driver (the IDF default) a read
// takes what the 64-byte RX FIFO holds and never blocks; while the FIFO is
// full the host's packets are NAKed and resent, so nothing is lost between
// polls.
static void key_console_task(void *arg)
{
    (void)arg;
    char line[TAILNET_KEY_LINE_MAX];
    char buf[64];
    size_t len = 0;
    bool overflow = false;
    for (;;) {
        ssize_t n = read(STDIN_FILENO, buf, sizeof(buf));
        if (n <= 0) {
            vTaskDelay(pdMS_TO_TICKS(100));
            continue;
        }
        for (ssize_t i = 0; i < n; i++) {
            char c = buf[i];
            if (c == '\r' || c == '\n') {
                if (!overflow) {
                    handle_line(line, len);
                }
                memset(line, 0, sizeof(line));
                len = 0;
                overflow = false;
            } else if (len < sizeof(line) - 1) {
                line[len++] = c;
            } else {
                overflow = true; // dropped whole, up to the next line end
            }
        }
        memset(buf, 0, sizeof(buf));
    }
}

void tailnet_key_console_start(void)
{
    if (xTaskCreate(key_console_task, "tailnet_key", 3072, NULL, 2, NULL) != pdPASS) {
        ESP_LOGE(TAG, "key console not started");
    }
}

static void load_auth_key(void)
{
    nvs_handle_t h;
    size_t len = sizeof(s_auth);
    s_auth[0] = '\0';
    if (nvs_open(NVS_NS, NVS_READONLY, &h) == ESP_OK) {
        if (nvs_get_str(h, NVS_AUTH, s_auth, &len) != ESP_OK) {
            s_auth[0] = '\0';
        }
        nvs_close(h);
    }
    s_auth_in_nvs = s_auth[0] != '\0';
}

// MicroLink saves its keys at its first start, so a node key means the Tab5
// has at least tried to join. If the control plane does not know the node,
// MicroLink reports NEEDS_LOGIN and the poll task stops it.
static bool has_node_key(void)
{
    nvs_handle_t h;
    size_t len = 0;
    bool ok = false;
    if (nvs_open(ML_NVS_NS, NVS_READONLY, &h) == ESP_OK) {
        ok = nvs_get_blob(h, ML_NVS_NODE_KEY, NULL, &len) == ESP_OK && len == 32;
        nvs_close(h);
    }
    return ok;
}

// After a join with the auth key (the node key alone logs in from now on), or
// when the control plane refuses it (MicroLink retries, then without it).
static void erase_auth_key(const char *why)
{
    nvs_handle_t h;
    esp_err_t err = nvs_open(NVS_NS, NVS_READWRITE, &h);
    if (err == ESP_OK) {
        err = nvs_erase_key(h, NVS_AUTH);
        if (err == ESP_OK) {
            err = nvs_commit(h);
        }
        nvs_close(h);
    }
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "auth key not erased: %s", esp_err_to_name(err));
        return;
    }
    s_auth_in_nvs = false;
    // MicroLink reads this buffer at each registration: empty it first, so a
    // later one goes without a key rather than with part of one.
    s_auth[0] = '\0';
    memset(s_auth, 0, sizeof(s_auth));
    ESP_LOGW(TAG, "auth key erased: %s", why);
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
    bool want = s_want && !s_need_key;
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
            if (s_need_key) {
                publish_idle(TAILNET_STATE_NEEDS_KEY);
            } else if (!s_want) {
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

        if (ms == ML_STATE_NEEDS_LOGIN) {
            // Without a usable auth key the control plane offers an
            // interactive login instead. Not here: stop and wait for a key.
            ESP_LOGW(TAG, "the control plane does not know this node: send an auth key (tools/tailnet_key.py)");
            s_need_key = true;
            s_unavailable = true;
            continue; // apply_switch() stops MicroLink
        }
        if (s_auth_in_nvs && connected) {
            erase_auth_key("joined with it; the node key logs in from now on");
        } else if (s_auth_in_nvs && ms == ML_STATE_AUTH_FAILED) {
            erase_auth_key("refused (used, expired or revoked); retrying with the node key");
        }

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

esp_err_t tailnet_start(const char *device_name)
{
    load_setting();
    load_auth_key();
    if (!s_auth_in_nvs && !has_node_key()) {
        ESP_LOGW(TAG, "never joined and no auth key: send one (tools/tailnet_key.py); tailnet off");
        s_unavailable = true;
        set_state_text(TAILNET_STATE_NEEDS_KEY);
        return ESP_ERR_INVALID_STATE;
    }
    ESP_LOGI(TAG, "logging in with %s", s_auth_in_nvs ? "the stored auth key" : "the stored node key only");
    microlink_config_t cfg = {
        .auth_key = s_auth, // "" = node key only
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
