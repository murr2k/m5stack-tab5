// Wi-Fi station through the ESP32-C6 (ESP-Hosted over SDIO), with saved
// networks (wifi_store.h) and runtime switching for the on-screen picker.
// The C6 must already be powered (expander 0x44 P0) before wifi_sta_start():
// esp_wifi_init() resets the C6 and starts the SDIO link exactly once.
//
// One manager task owns all Wi-Fi control calls, so scans, switches and
// reconnects never interleave. Everything below except wifi_sta_start() is
// non-blocking and safe to call from the LVGL task.
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "esp_err.h"
#include "esp_netif.h"
#include "freertos/FreeRTOS.h"

// Starts the station and joins the most recently used saved network; with
// none saved it waits for wifi_sta_request_select(). Keeps reconnecting with
// backoff; after repeated failures it scans and moves to the strongest saved
// network in range. Call after wifi_store_load().
esp_err_t wifi_sta_start(void);

// Blocks until an IPv4 address is assigned or the timeout expires.
bool wifi_sta_wait_ip(TickType_t timeout);

bool wifi_sta_is_connected(void);
esp_netif_t *wifi_sta_netif(void);

// Counts IP acquisitions: changes on every (re)connect, to any network.
uint32_t wifi_sta_conn_gen(void);

// SSID of the network currently connected (empty when not connected).
bool wifi_sta_current_ssid(char *out, size_t len);

// Queries the AP (an RPC to the C6) and updates the shared status. With log,
// also logs AP, RSSI, channel, PHY mode, IP, gateway and DNS.
void wifi_sta_poll(bool log);

// --- Picker interface ---

#define WIFI_SCAN_MAX 20

typedef struct {
    char ssid[33];
    int8_t rssi;
    bool secured;
} wifi_scan_entry_t;

// Starts a scan (about 2 to 4 s). Results replace the previous ones.
void wifi_sta_request_scan(void);
// Copies the latest results (strongest first, one entry per SSID). seq
// changes when a scan completes; busy is true while one runs.
int wifi_sta_get_scan(wifi_scan_entry_t *out, int max, uint32_t *seq, bool *busy);

typedef enum {
    WIFI_SELECT_IDLE,
    WIFI_SELECT_BUSY,
    WIFI_SELECT_OK,
    WIFI_SELECT_FAILED,
} wifi_select_state_t;

// Switches to ssid. pass NULL = use the saved password. On success the
// network is saved and moved to the front; if no IP arrives within 20 s the
// previous network is rejoined.
void wifi_sta_request_select(const char *ssid, const char *pass);
// State of the last request and a one-line message for the screen.
wifi_select_state_t wifi_sta_get_select(char *msg, size_t len);
