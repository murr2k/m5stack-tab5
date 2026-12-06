// Wi-Fi station through the ESP32-C6 (ESP-Hosted over SDIO).
// The C6 must already be powered (expander 0x44 P0) before wifi_sta_start():
// esp_wifi_init() resets the C6 and starts the SDIO link exactly once.
#pragma once

#include <stdbool.h>
#include "esp_err.h"
#include "esp_netif.h"
#include "freertos/FreeRTOS.h"

// Starts the station and keeps it connected (reconnects with backoff).
esp_err_t wifi_sta_start(const char *ssid, const char *password);

// Blocks until an IPv4 address is assigned or the timeout expires.
bool wifi_sta_wait_ip(TickType_t timeout);

bool wifi_sta_is_connected(void);
esp_netif_t *wifi_sta_netif(void);

// Queries the AP (an RPC to the C6) and updates the shared status. With log,
// also logs AP, RSSI, channel, PHY mode, IP, gateway and DNS.
void wifi_sta_poll(bool log);
