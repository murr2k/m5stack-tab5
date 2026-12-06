#include "wifi_sta.h"

#include <stdarg.h>
#include <stdio.h>
#include <string.h>
#include "esp_check.h"
#include "esp_event.h"
#include "esp_log.h"
#include "esp_mac.h"
#include "esp_wifi.h"
#include "freertos/event_groups.h"
#include "freertos/queue.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "devname.h"
#include "status.h"
#include "wifi_store.h"

static const char *TAG = "wifi";

#define BIT_GOT_IP BIT0
#define BIT_SCAN_DONE BIT1

#define SWITCH_TIMEOUT_MS 20000
#define FAILS_BEFORE_ROAM 4
#define BACKOFF_MAX_MS 30000
#define SCAN_RECORDS 32

typedef enum { MSG_START, MSG_DISCONNECTED, MSG_GOT_IP, MSG_SCAN, MSG_SELECT } msg_type_t;

typedef struct {
    msg_type_t type;
    uint16_t reason; // MSG_DISCONNECTED
    bool use_saved;  // MSG_SELECT
    wifi_cred_t cred;
} msg_t;

static EventGroupHandle_t s_events;
static QueueHandle_t s_queue;
static esp_netif_t *s_netif;

// Manager task state (only the manager task touches these).
static wifi_cred_t s_cur;       // network being joined, or joined
static bool s_have_cur;
static bool s_connected;
static int s_fails;
static uint32_t s_backoff_ms = 1000;
static TickType_t s_retry_at;   // 0 = no retry pending
static bool s_switching;        // a picker request is in progress
static wifi_cred_t s_prev;      // fallback if the switch fails
static bool s_have_prev;
static TickType_t s_switch_deadline;
static uint16_t s_last_reason;
static wifi_scan_entry_t s_found[WIFI_SCAN_MAX]; // last scan, for roaming
static int s_found_n;

// Shared with other tasks, guarded by s_lock.
static SemaphoreHandle_t s_lock;
static wifi_scan_entry_t s_scan[WIFI_SCAN_MAX];
static int s_scan_n;
static uint32_t s_scan_seq;
static bool s_scan_busy;
static wifi_select_state_t s_sel_state = WIFI_SELECT_IDLE;
static char s_sel_msg[96];
static char s_conn_ssid[33];
static uint32_t s_conn_gen;

static void lock(void) { xSemaphoreTake(s_lock, portMAX_DELAY); }
static void unlock(void) { xSemaphoreGive(s_lock); }

static void set_note(const char *fmt, ...)
{
    char buf[sizeof(((app_status_t *)0)->wifi_note)];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(buf, sizeof(buf), fmt, ap);
    va_end(ap);
    app_status_t *st = status_lock();
    strlcpy(st->wifi_note, buf, sizeof(st->wifi_note));
    status_unlock();
}

static void set_select(wifi_select_state_t state, const char *fmt, ...)
{
    lock();
    s_sel_state = state;
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(s_sel_msg, sizeof(s_sel_msg), fmt, ap);
    va_end(ap);
    unlock();
}

static const char *reason_text(uint16_t r)
{
    switch (r) {
    case WIFI_REASON_4WAY_HANDSHAKE_TIMEOUT:
    case WIFI_REASON_HANDSHAKE_TIMEOUT:
    case WIFI_REASON_AUTH_FAIL:
    case WIFI_REASON_MIC_FAILURE:
        return "wrong password?";
    case WIFI_REASON_NO_AP_FOUND:
        return "network not found";
    case WIFI_REASON_NO_AP_FOUND_W_COMPATIBLE_SECURITY:
    case WIFI_REASON_NO_AP_FOUND_IN_AUTHMODE_THRESHOLD:
        return "unsupported security mode";
    case WIFI_REASON_NO_AP_FOUND_IN_RSSI_THRESHOLD:
        return "signal too weak";
    case WIFI_REASON_ASSOC_FAIL:
    case WIFI_REASON_CONNECTION_FAIL:
        return "association failed";
    case 0:
        return "no address from DHCP";
    default:
        return "connection failed";
    }
}

// --- Event handler (default event loop task): forward to the manager ---

static void post(msg_type_t type, uint16_t reason)
{
    msg_t m = {.type = type, .reason = reason};
    if (xQueueSend(s_queue, &m, 0) != pdTRUE) {
        ESP_LOGW(TAG, "manager queue full, event %d dropped", type);
    }
}

static void on_event(void *arg, esp_event_base_t base, int32_t id, void *data)
{
    if (base == WIFI_EVENT && id == WIFI_EVENT_STA_START) {
        post(MSG_START, 0);
    } else if (base == WIFI_EVENT && id == WIFI_EVENT_STA_CONNECTED) {
        const wifi_event_sta_connected_t *e = data;
        ESP_LOGI(TAG, "associated with \"%.*s\": ch %u, auth %d", e->ssid_len, (const char *)e->ssid, e->channel,
                 e->authmode);
    } else if (base == WIFI_EVENT && id == WIFI_EVENT_STA_DISCONNECTED) {
        const wifi_event_sta_disconnected_t *e = data;
        xEventGroupClearBits(s_events, BIT_GOT_IP);
        status_lock()->wifi_up = false;
        status_unlock();
        lock();
        s_conn_ssid[0] = '\0';
        unlock();
        post(MSG_DISCONNECTED, e->reason);
    } else if (base == WIFI_EVENT && id == WIFI_EVENT_SCAN_DONE) {
        xEventGroupSetBits(s_events, BIT_SCAN_DONE);
    } else if (base == IP_EVENT && id == IP_EVENT_STA_GOT_IP) {
        const ip_event_got_ip_t *e = data;
        ESP_LOGI(TAG, "got IP " IPSTR " gw " IPSTR, IP2STR(&e->ip_info.ip), IP2STR(&e->ip_info.gw));
        app_status_t *st = status_lock();
        st->wifi_up = true;
        snprintf(st->ip, sizeof(st->ip), IPSTR, IP2STR(&e->ip_info.ip));
        snprintf(st->gw, sizeof(st->gw), IPSTR, IP2STR(&e->ip_info.gw));
        status_unlock();
        post(MSG_GOT_IP, 0);
    }
}

// --- Manager task ---

static void connect_to(const wifi_cred_t *c)
{
    wifi_config_t cfg = {
        .sta = {
            .threshold.authmode = c->pass[0] ? WIFI_AUTH_WPA2_PSK : WIFI_AUTH_OPEN,
            .pmf_cfg = {.capable = true, .required = false},
        },
    };
    strlcpy((char *)cfg.sta.ssid, c->ssid, sizeof(cfg.sta.ssid));
    strlcpy((char *)cfg.sta.password, c->pass, sizeof(cfg.sta.password));

    // Stop any connection or attempt; its DISCONNECTED event carries
    // WIFI_REASON_ASSOC_LEAVE and is ignored below.
    esp_wifi_disconnect();
    esp_err_t err;
    for (int i = 0; (err = esp_wifi_set_config(WIFI_IF_STA, &cfg)) == ESP_ERR_WIFI_STATE && i < 20; i++) {
        vTaskDelay(pdMS_TO_TICKS(50)); // the C6 is still leaving the old AP
    }
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "set_config: %s", esp_err_to_name(err));
    }
    s_cur = *c;
    s_have_cur = true;
    s_connected = false;
    s_retry_at = 0;
    set_note("Connecting to %s", c->ssid);
    ESP_LOGI(TAG, "connecting to \"%s\"", c->ssid);
    esp_wifi_connect();
}

static int cmp_rssi(const void *a, const void *b)
{
    return ((const wifi_scan_entry_t *)b)->rssi - ((const wifi_scan_entry_t *)a)->rssi;
}

static void do_scan(void)
{
    static wifi_ap_record_t recs[SCAN_RECORDS];
    // A scan is refused while a connection attempt runs: stop it, rejoin after.
    bool resume = false;
    if (!s_connected && s_have_cur) {
        esp_wifi_disconnect();
        s_retry_at = 0;
        resume = true;
    }
    xEventGroupClearBits(s_events, BIT_SCAN_DONE);
    wifi_scan_config_t sc = {0};
    esp_err_t err = esp_wifi_scan_start(&sc, false);
    int n = 0;
    if (err == ESP_OK &&
        (xEventGroupWaitBits(s_events, BIT_SCAN_DONE, pdTRUE, pdTRUE, pdMS_TO_TICKS(10000)) & BIT_SCAN_DONE)) {
        uint16_t num = SCAN_RECORDS;
        if (esp_wifi_scan_get_ap_records(&num, recs) == ESP_OK) {
            for (int i = 0; i < num; i++) {
                const char *ssid = (const char *)recs[i].ssid;
                if (!ssid[0]) {
                    continue; // hidden network
                }
                int j = 0;
                while (j < n && strcmp(s_found[j].ssid, ssid) != 0) {
                    j++;
                }
                if (j == n) { // new SSID (one entry per SSID: strongest BSSID wins)
                    if (n == WIFI_SCAN_MAX) {
                        continue;
                    }
                    strlcpy(s_found[n].ssid, ssid, sizeof(s_found[n].ssid));
                    s_found[n].rssi = recs[i].rssi;
                    s_found[n].secured = recs[i].authmode != WIFI_AUTH_OPEN;
                    n++;
                } else if (recs[i].rssi > s_found[j].rssi) {
                    s_found[j].rssi = recs[i].rssi;
                }
            }
        }
        qsort(s_found, n, sizeof(s_found[0]), cmp_rssi);
        ESP_LOGI(TAG, "scan: %d network(s)", n);
    } else {
        ESP_LOGW(TAG, "scan failed: %s", err == ESP_OK ? "timeout" : esp_err_to_name(err));
        esp_wifi_scan_stop();
        esp_wifi_clear_ap_list();
    }
    s_found_n = n;
    lock();
    memcpy(s_scan, s_found, n * sizeof(s_found[0]));
    s_scan_n = n;
    s_scan_seq++;
    s_scan_busy = false;
    unlock();
    if (resume) {
        s_retry_at = xTaskGetTickCount(); // rejoin now
    }
}

// Repeated failures: move to the strongest saved network in range, or failing
// that to the next saved network in order.
static void roam(void)
{
    ESP_LOGW(TAG, "\"%s\" failed %d times; looking for another saved network", s_cur.ssid, s_fails);
    do_scan();
    wifi_cred_t next;
    bool found = false;
    for (int i = 0; i < s_found_n && !found; i++) { // strongest first
        found = wifi_store_find(s_found[i].ssid, &next);
    }
    if (!found) {
        int n = wifi_store_count();
        int idx = 0;
        for (int i = 0; i < n; i++) {
            wifi_cred_t c;
            if (wifi_store_get(i, &c) && strcmp(c.ssid, s_cur.ssid) == 0) {
                idx = (i + 1) % n;
                break;
            }
        }
        found = wifi_store_get(idx, &next);
    }
    s_fails = 0;
    s_backoff_ms = 1000;
    if (found) {
        connect_to(&next);
    }
}

static void switch_failed(void)
{
    s_switching = false;
    char failed[33];
    strlcpy(failed, s_cur.ssid, sizeof(failed));
    const char *why = reason_text(s_last_reason);
    ESP_LOGW(TAG, "could not join \"%s\" (%s, reason %u)", failed, why, s_last_reason);

    wifi_cred_t back;
    bool have = s_have_prev;
    if (have) {
        back = s_prev;
    } else {
        have = wifi_store_get(0, &back);
    }
    s_fails = 0;
    s_backoff_ms = 1000;
    if (have && (strcmp(back.ssid, s_cur.ssid) != 0 || strcmp(back.pass, s_cur.pass) != 0)) {
        set_select(WIFI_SELECT_FAILED, "Could not join %s: %s Back on %s.", failed, why, back.ssid);
        connect_to(&back);
    } else {
        set_select(WIFI_SELECT_FAILED, "Could not join %s: %s", failed, why);
        esp_wifi_disconnect();
        s_have_cur = false;
        set_note("Not connected");
    }
}

static void handle(const msg_t *m)
{
    TickType_t now = xTaskGetTickCount();
    switch (m->type) {
    case MSG_START: {
        wifi_cred_t c;
        if (wifi_store_get(0, &c)) {
            connect_to(&c);
        } else {
            ESP_LOGW(TAG, "no saved network: choose one on the screen");
            set_note("No saved network");
        }
        break;
    }
    case MSG_GOT_IP:
        s_connected = true;
        s_fails = 0;
        s_backoff_ms = 1000;
        s_retry_at = 0;
        lock();
        strlcpy(s_conn_ssid, s_cur.ssid, sizeof(s_conn_ssid));
        s_conn_gen++;
        unlock();
        xEventGroupSetBits(s_events, BIT_GOT_IP);
        set_note("");
        wifi_store_put(s_cur.ssid, s_cur.pass); // most recent first (no write if unchanged)
        if (s_switching) {
            s_switching = false;
            set_select(WIFI_SELECT_OK, "Connected to %s", s_cur.ssid);
        }
        break;
    case MSG_DISCONNECTED:
        if (m->reason == WIFI_REASON_ASSOC_LEAVE || !s_have_cur) {
            break; // our own disconnect (switch, scan), or nothing to rejoin
        }
        s_connected = false;
        s_last_reason = m->reason;
        if (s_switching) {
            ESP_LOGW(TAG, "\"%s\": reason %u, retrying until the switch times out", s_cur.ssid, m->reason);
            s_retry_at = now + pdMS_TO_TICKS(1000);
            break;
        }
        s_fails++;
        ESP_LOGW(TAG, "disconnected from \"%s\" (reason %u), retry %d in %lu ms", s_cur.ssid, m->reason, s_fails,
                 (unsigned long)s_backoff_ms);
        if (s_fails >= FAILS_BEFORE_ROAM && wifi_store_count() > 1) {
            roam();
            break;
        }
        set_note("Retrying %s", s_cur.ssid);
        s_retry_at = now + pdMS_TO_TICKS(s_backoff_ms);
        s_backoff_ms = s_backoff_ms * 2 > BACKOFF_MAX_MS ? BACKOFF_MAX_MS : s_backoff_ms * 2;
        break;
    case MSG_SCAN:
        if (s_switching) {
            lock();
            s_scan_busy = false;
            s_scan_seq++; // previous results stand
            unlock();
        } else {
            do_scan();
        }
        break;
    case MSG_SELECT: {
        wifi_cred_t c = m->cred;
        if (m->use_saved && !wifi_store_find(c.ssid, &c)) {
            set_select(WIFI_SELECT_FAILED, "%s is not saved", c.ssid);
            break;
        }
        if (s_connected && strcmp(c.ssid, s_cur.ssid) == 0 && strcmp(c.pass, s_cur.pass) == 0) {
            set_select(WIFI_SELECT_OK, "Connected to %s", c.ssid);
            break;
        }
        s_prev = s_cur;
        s_have_prev = s_have_cur;
        s_switching = true;
        s_last_reason = 0;
        s_switch_deadline = now + pdMS_TO_TICKS(SWITCH_TIMEOUT_MS);
        connect_to(&c);
        break;
    }
    }
}

static void manager_task(void *arg)
{
    for (;;) {
        TickType_t now = xTaskGetTickCount();
        TickType_t wait = portMAX_DELAY;
        if (s_retry_at) {
            wait = (int32_t)(s_retry_at - now) > 0 ? s_retry_at - now : 0;
        }
        if (s_switching) {
            TickType_t d = (int32_t)(s_switch_deadline - now) > 0 ? s_switch_deadline - now : 0;
            wait = d < wait ? d : wait;
        }
        msg_t m;
        if (xQueueReceive(s_queue, &m, wait) == pdTRUE) {
            handle(&m);
        }
        now = xTaskGetTickCount();
        if (s_switching && (int32_t)(now - s_switch_deadline) >= 0) {
            switch_failed();
        }
        if (s_retry_at && (int32_t)(now - s_retry_at) >= 0) {
            s_retry_at = 0;
            if (s_have_cur && !s_connected) {
                esp_wifi_connect();
            }
        }
    }
}

// --- Public API ---

esp_err_t wifi_sta_start(void)
{
    s_events = xEventGroupCreate();
    s_queue = xQueueCreate(8, sizeof(msg_t));
    s_lock = xSemaphoreCreateMutex();

    ESP_RETURN_ON_ERROR(esp_netif_init(), TAG, "netif init");
    esp_err_t err = esp_event_loop_create_default();
    if (err != ESP_OK && err != ESP_ERR_INVALID_STATE) {
        return err;
    }
    s_netif = esp_netif_create_default_wifi_sta();
    // DHCP option 12; must be set before the DHCP client starts.
    if (esp_netif_set_hostname(s_netif, devname_active()) != ESP_OK) {
        ESP_LOGW(TAG, "could not set hostname \"%s\"", devname_active());
    }

    ESP_RETURN_ON_ERROR(esp_event_handler_register(WIFI_EVENT, ESP_EVENT_ANY_ID, on_event, NULL), TAG, "reg");
    ESP_RETURN_ON_ERROR(esp_event_handler_register(IP_EVENT, IP_EVENT_STA_GOT_IP, on_event, NULL), TAG, "reg");

    // Resets the C6 and brings up the SDIO transport (ESP-Hosted).
    wifi_init_config_t init = WIFI_INIT_CONFIG_DEFAULT();
    ESP_RETURN_ON_ERROR(esp_wifi_init(&init), TAG, "esp_wifi_init (C6 link)");
    ESP_RETURN_ON_ERROR(esp_wifi_set_mode(WIFI_MODE_STA), TAG, "set mode");

    // The manager must exist before STA_START arrives.
    if (xTaskCreate(manager_task, "wifi_mgr", 6144, NULL, 5, NULL) != pdPASS) {
        return ESP_ERR_NO_MEM;
    }
    ESP_RETURN_ON_ERROR(esp_wifi_start(), TAG, "start");
    // No modem sleep: the default (MIN_MODEM) holds inbound packets until the
    // next DTIM beacon, adding up to ~300 ms of jitter to tailnet traffic. The
    // radio's draw is small next to the display backlight.
    esp_err_t ps = esp_wifi_set_ps(WIFI_PS_NONE);
    if (ps != ESP_OK) {
        ESP_LOGW(TAG, "set_ps(NONE): %s", esp_err_to_name(ps));
    }
    return ESP_OK;
}

bool wifi_sta_wait_ip(TickType_t timeout)
{
    return xEventGroupWaitBits(s_events, BIT_GOT_IP, pdFALSE, pdTRUE, timeout) & BIT_GOT_IP;
}

bool wifi_sta_is_connected(void)
{
    return s_events && (xEventGroupGetBits(s_events) & BIT_GOT_IP);
}

esp_netif_t *wifi_sta_netif(void) { return s_netif; }

uint32_t wifi_sta_conn_gen(void)
{
    lock();
    uint32_t g = s_conn_gen;
    unlock();
    return g;
}

bool wifi_sta_current_ssid(char *out, size_t len)
{
    lock();
    strlcpy(out, s_conn_ssid, len);
    unlock();
    return out[0] != '\0';
}

void wifi_sta_request_scan(void)
{
    lock();
    bool busy = s_scan_busy;
    s_scan_busy = true;
    unlock();
    if (busy) {
        return;
    }
    msg_t m = {.type = MSG_SCAN};
    if (xQueueSend(s_queue, &m, 0) != pdTRUE) {
        lock();
        s_scan_busy = false;
        unlock();
    }
}

int wifi_sta_get_scan(wifi_scan_entry_t *out, int max, uint32_t *seq, bool *busy)
{
    lock();
    int n = s_scan_n < max ? s_scan_n : max;
    memcpy(out, s_scan, n * sizeof(s_scan[0]));
    if (seq) {
        *seq = s_scan_seq;
    }
    if (busy) {
        *busy = s_scan_busy;
    }
    unlock();
    return n;
}

void wifi_sta_request_select(const char *ssid, const char *pass)
{
    msg_t m = {.type = MSG_SELECT, .use_saved = pass == NULL};
    strlcpy(m.cred.ssid, ssid, sizeof(m.cred.ssid));
    strlcpy(m.cred.pass, pass ? pass : "", sizeof(m.cred.pass));
    set_select(WIFI_SELECT_BUSY, "Connecting to %s", ssid);
    if (xQueueSend(s_queue, &m, 0) != pdTRUE) {
        set_select(WIFI_SELECT_FAILED, "Busy, try again");
    }
    memset(&m, 0, sizeof(m)); // don't leave the password on the stack
}

wifi_select_state_t wifi_sta_get_select(char *msg, size_t len)
{
    lock();
    wifi_select_state_t s = s_sel_state;
    if (msg) {
        strlcpy(msg, s_sel_msg, len);
    }
    unlock();
    return s;
}

static const char *phy_name(const wifi_ap_record_t *ap)
{
    if (ap->phy_11ax) return "11ax";
    if (ap->phy_11n) return "11n";
    if (ap->phy_11g) return "11g";
    if (ap->phy_11b) return "11b";
    return "?";
}

void wifi_sta_poll(bool log)
{
    wifi_ap_record_t ap;
    if (esp_wifi_sta_get_ap_info(&ap) == ESP_OK) {
        app_status_t *st = status_lock();
        strlcpy(st->ssid, (const char *)ap.ssid, sizeof(st->ssid));
        st->rssi = ap.rssi;
        st->channel = ap.primary;
        strlcpy(st->phy, phy_name(&ap), sizeof(st->phy));
        status_unlock();
        if (log) {
            ESP_LOGI(TAG, "AP \"%s\" " MACSTR " ch %u rssi %d dBm, %s", (const char *)ap.ssid, MAC2STR(ap.bssid),
                     ap.primary, ap.rssi, phy_name(&ap));
        }
    }
    if (!log) {
        return;
    }
    esp_netif_ip_info_t ip;
    if (esp_netif_get_ip_info(s_netif, &ip) == ESP_OK) {
        ESP_LOGI(TAG, "IP " IPSTR "/" IPSTR " gw " IPSTR, IP2STR(&ip.ip), IP2STR(&ip.netmask), IP2STR(&ip.gw));
    }
    for (int i = ESP_NETIF_DNS_MAIN; i <= ESP_NETIF_DNS_BACKUP; i++) {
        esp_netif_dns_info_t dns;
        if (esp_netif_get_dns_info(s_netif, i, &dns) == ESP_OK && dns.ip.u_addr.ip4.addr) {
            ESP_LOGI(TAG, "DNS%d " IPSTR, i + 1, IP2STR(&dns.ip.u_addr.ip4));
        }
    }
}
