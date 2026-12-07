// Tailnet client (MicroLink, Tailscale-compatible) and a UDP echo service.
#pragma once

#include <stdbool.h>
#include "esp_err.h"

#define TAILNET_ECHO_PORT 9000

// Joins the tailnet with auth_key and starts a 1 s status poll. Does nothing
// (returns ESP_ERR_INVALID_STATE) when auth_key is empty: MicroLink would
// otherwise fall back to interactive login. Call after Wi-Fi is up and the
// clock is valid (TLS certificate checks need the date).
esp_err_t tailnet_start(const char *auth_key, const char *device_name);

// On/off switch, saved in NVS (namespace "tailnet"), on by default. Takes
// effect at once: the poll task stops MicroLink (closing the echo socket
// first) or starts it again. Before tailnet_start() it only sets what that
// will do. Any task; the UI calls it.
void tailnet_set_enabled(bool on);
bool tailnet_enabled(void);

// False once tailnet_start() found it cannot run (no auth key, init failed).
bool tailnet_available(void);
