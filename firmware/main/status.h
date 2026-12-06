// Shared app state, written by the Wi-Fi, probe and time code, read by the UI.
// Keeps the LVGL task off slow calls (Wi-Fi queries are RPCs to the C6).
#pragma once

#include <stdbool.h>
#include <stdint.h>
#include <time.h>

// ISO_NA: connected to a network other than the build-time home SSID, whose
// LAN the probe targets belong to.
typedef enum { ISO_NOT_RUN, ISO_PASS, ISO_FAIL, ISO_NA } iso_state_t;

typedef struct {
    bool wifi_up; // associated and has an IPv4 address
    char ssid[33];
    char ip[16];
    char gw[16];
    int8_t rssi;
    uint8_t channel;
    char phy[8];
    char wifi_note[48]; // "Connecting to X", "No saved network", ... ("" when up)

    char c6_fw[16];

    iso_state_t iso;
    int iso_blocked, iso_total;

    // Tailnet (MicroLink). ts_state is a short display string.
    char ts_state[20];
    bool ts_connected;
    char ts_ip[16];
    int ts_peer_count;
    struct {
        char name[24];
        bool online, direct;
    } ts_peers[3];
    uint32_t ts_echo_count;

    bool rtc_ok;       // RX8130 answered
    bool rtc_restored; // system time came from the RTC at boot
    bool ntp_synced;
    time_t last_ntp;
} app_status_t;

void status_init(void);

// Lock, edit the fields, unlock. Keep the critical section short.
app_status_t *status_lock(void);
void status_unlock(void);

// Copy of the current state.
void status_get(app_status_t *out);
