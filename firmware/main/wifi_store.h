// Saved Wi-Fi networks, kept in NVS and ordered by most recent successful use.
// Passwords are stored unencrypted (flash encryption is off on this unit).
#pragma once

#include <stdbool.h>
#include "esp_err.h"

#define WIFI_STORE_MAX 8

typedef struct {
    char ssid[33];
    char pass[65]; // "" = open network
} wifi_cred_t;

// Loads the list. Call after nvs_flash_init().
esp_err_t wifi_store_load(void);

int wifi_store_count(void);
// i = 0 is the most recently used network.
bool wifi_store_get(int i, wifi_cred_t *out);
bool wifi_store_find(const char *ssid, wifi_cred_t *out);

// Inserts or updates ssid and moves it to the front.
esp_err_t wifi_store_put(const char *ssid, const char *pass);
esp_err_t wifi_store_forget(const char *ssid);
