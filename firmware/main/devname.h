// Device name: the DHCP hostname on Wi-Fi and the tailnet hostname (Tailscale
// lowercases it). Stored in NVS, editable on screen; a restart applies it.
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include "esp_err.h"

#define DEVNAME_MAX 32 // characters, one DNS label

// Loads the saved name, or CONFIG_APP_DEVICE_NAME. Call after nvs_flash_init().
void devname_load(void);

// The name in effect since boot (what the network and tailnet use).
const char *devname_active(void);

// The saved name (differs from devname_active() after an unapplied rename).
void devname_get_saved(char *out, size_t len);

// 1 to 32 of A-Z a-z 0-9 and '-', not starting or ending with '-'.
bool devname_valid(const char *name);

// Validates and saves; takes effect at the next boot.
esp_err_t devname_save(const char *name);

// Characters the on-screen editor accepts.
#define DEVNAME_CHARS "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789-"
