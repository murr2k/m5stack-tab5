// Tailnet client (MicroLink, Tailscale-compatible) and a UDP echo service.
#pragma once

#include <stdbool.h>
#include "esp_err.h"

#define TAILNET_ECHO_PORT 9000

// The auth key is never compiled in or kept on the card. tools/tailnet_key.py
// sends it over the USB console as one line, TAILNET_KEY_CMD " tskey-...".
#define TAILNET_KEY_CMD "tailnet-key"
#define TAILNET_KEY_LINE_MAX 192

// Status text (and tailnet_available() false) when the Tab5 has neither an
// auth key nor a node that the control plane knows.
#define TAILNET_STATE_NEEDS_KEY "Needs a key"

// Starts a low-priority task that reads console lines. A valid
// TAILNET_KEY_CMD line stores the key in NVS (namespace "tailnet"), logs
// "auth key (N characters) stored" (never the key) and restarts; an invalid
// one logs "auth key rejected". Call once at boot, after nvs_flash_init().
void tailnet_key_console_start(void);

// Joins the tailnet as device_name and starts a 1 s status poll. Uses the
// auth key in NVS if there is one, else MicroLink's stored node key (a Tab5
// that joined before logs in again without an auth key). The auth key is
// erased from NVS after the first successful join with it (from then on the
// node key is enough) or when the control plane refuses it (MicroLink then
// retries without it). With neither, or if the control plane asks for an
// interactive login, the tailnet stays off with TAILNET_STATE_NEEDS_KEY. Call
// after Wi-Fi is up and the clock is valid (TLS certificate checks need the
// date).
esp_err_t tailnet_start(const char *device_name);

// On/off switch, saved in NVS (namespace "tailnet"), on by default. Takes
// effect at once: the poll task stops MicroLink (closing the echo socket
// first) or starts it again. Before tailnet_start() it only sets what that
// will do. Any task; the UI calls it.
void tailnet_set_enabled(bool on);
bool tailnet_enabled(void);

// False once the tailnet cannot run (needs a key, init failed).
bool tailnet_available(void);
