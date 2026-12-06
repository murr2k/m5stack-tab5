#include "wifi_sta.h"

#include <stdio.h>
#include <string.h>
#include "esp_check.h"
#include "esp_event.h"
#include "esp_log.h"
#include "esp_mac.h"
#include "esp_wifi.h"
#include "freertos/event_groups.h"
#include "freertos/timers.h"
#include "status.h"

static const char *TAG = "wifi";

#define BIT_GOT_IP BIT0

static EventGroupHandle_t s_events;
static esp_netif_t *s_netif;
static TimerHandle_t s_retry_timer;
static uint32_t s_backoff_ms = 1000;

static void retry_cb(TimerHandle_t t)
{
    (void)t;
    esp_wifi_connect();
}

static void on_event(void *arg, esp_event_base_t base, int32_t id, void *data)
{
    if (base == WIFI_EVENT && id == WIFI_EVENT_STA_START) {
        esp_wifi_connect();
    } else if (base == WIFI_EVENT && id == WIFI_EVENT_STA_CONNECTED) {
        const wifi_event_sta_connected_t *e = data;
        ESP_LOGI(TAG, "associated: ch %u, auth %d", e->channel, e->authmode);
        s_backoff_ms = 1000;
    } else if (base == WIFI_EVENT && id == WIFI_EVENT_STA_DISCONNECTED) {
        const wifi_event_sta_disconnected_t *e = data;
        xEventGroupClearBits(s_events, BIT_GOT_IP);
        status_lock()->wifi_up = false;
        status_unlock();
        ESP_LOGW(TAG, "disconnected (reason %u, rssi %d), retry in %lu ms", e->reason, e->rssi,
                 (unsigned long)s_backoff_ms);
        xTimerChangePeriod(s_retry_timer, pdMS_TO_TICKS(s_backoff_ms), 0);
        xTimerStart(s_retry_timer, 0);
        s_backoff_ms = s_backoff_ms * 2 > 30000 ? 30000 : s_backoff_ms * 2;
    } else if (base == IP_EVENT && id == IP_EVENT_STA_GOT_IP) {
        const ip_event_got_ip_t *e = data;
        ESP_LOGI(TAG, "got IP " IPSTR " gw " IPSTR, IP2STR(&e->ip_info.ip), IP2STR(&e->ip_info.gw));
        app_status_t *st = status_lock();
        st->wifi_up = true;
        snprintf(st->ip, sizeof(st->ip), IPSTR, IP2STR(&e->ip_info.ip));
        snprintf(st->gw, sizeof(st->gw), IPSTR, IP2STR(&e->ip_info.gw));
        status_unlock();
        xEventGroupSetBits(s_events, BIT_GOT_IP);
    }
}

esp_err_t wifi_sta_start(const char *ssid, const char *password)
{
    s_events = xEventGroupCreate();
    s_retry_timer = xTimerCreate("wifi_retry", pdMS_TO_TICKS(1000), pdFALSE, NULL, retry_cb);

    ESP_RETURN_ON_ERROR(esp_netif_init(), TAG, "netif init");
    esp_err_t err = esp_event_loop_create_default();
    if (err != ESP_OK && err != ESP_ERR_INVALID_STATE) {
        return err;
    }
    s_netif = esp_netif_create_default_wifi_sta();

    ESP_RETURN_ON_ERROR(esp_event_handler_register(WIFI_EVENT, ESP_EVENT_ANY_ID, on_event, NULL), TAG, "reg");
    ESP_RETURN_ON_ERROR(esp_event_handler_register(IP_EVENT, IP_EVENT_STA_GOT_IP, on_event, NULL), TAG, "reg");

    // Resets the C6 and brings up the SDIO transport (ESP-Hosted).
    wifi_init_config_t init = WIFI_INIT_CONFIG_DEFAULT();
    ESP_RETURN_ON_ERROR(esp_wifi_init(&init), TAG, "esp_wifi_init (C6 link)");

    wifi_config_t cfg = {
        .sta = {
            .threshold.authmode = WIFI_AUTH_WPA2_PSK,
            .pmf_cfg = {.capable = true, .required = false},
        },
    };
    strlcpy((char *)cfg.sta.ssid, ssid, sizeof(cfg.sta.ssid));
    strlcpy((char *)cfg.sta.password, password, sizeof(cfg.sta.password));

    ESP_RETURN_ON_ERROR(esp_wifi_set_mode(WIFI_MODE_STA), TAG, "set mode");
    ESP_RETURN_ON_ERROR(esp_wifi_set_config(WIFI_IF_STA, &cfg), TAG, "set config");
    ESP_RETURN_ON_ERROR(esp_wifi_start(), TAG, "start");
    // No modem sleep: the default (MIN_MODEM) holds inbound packets until the
    // next DTIM beacon, adding up to ~300 ms of jitter to tailnet traffic. The
    // radio's draw is small next to the display backlight.
    esp_err_t ps = esp_wifi_set_ps(WIFI_PS_NONE);
    if (ps != ESP_OK) {
        ESP_LOGW(TAG, "set_ps(NONE): %s", esp_err_to_name(ps));
    }
    ESP_LOGI(TAG, "connecting to \"%s\"", ssid);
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
