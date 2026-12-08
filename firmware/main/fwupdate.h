// App images from the SD card, written to the OTA slot that is not running
// (A = ota_0, B = ota_1). With bootloader rollback on, a new image boots "on
// trial" and has to confirm itself (fw_confirm_later); one that crashes or
// never confirms (an image without this code, such as v0.1.0) is replaced by
// the last confirmed image at the next restart.
#pragma once

#include <stdbool.h>
#include <stdint.h>
#include "esp_err.h"

#define FW_MAX_FILES 24
#define FW_DIR "/firmware" // also scanned: the card's root

// Every image built from 2026-12-08 on carries this right after its
// esp_app_desc_t (IDF's .rodata_custom_desc, fwupdate.c), so at a fixed
// offset in the file and in a slot. An image without it (v0.1.0 and earlier
// builds) may have no picker: once it runs, only a restart (rollback) or USB
// brings the Tab5 back.
typedef struct {
    uint32_t magic; // FW_DESC_MAGIC
    uint32_t caps;  // FW_CAP_*
} fw_desc_t;
#define FW_DESC_MAGIC 0x57463554u // "T5FW"
#define FW_CAP_PICKER (1u << 0)   // has this picker and confirms itself

typedef struct {
    char path[128];         // full VFS path
    char name[72];          // shown: path below the mount point
    uint32_t size;
    char project[32], version[32], idf[32], date[16], time[16];
    bool ok;                // installable
    bool running;           // same ELF SHA-256 as the running image
    bool picker;            // carries FW_CAP_PICKER
    char why[64];           // why not, when !ok
} fw_file_t;

typedef struct {
    char label;             // 'A' or 'B'
    bool present;           // holds an app description
    bool picker;            // carries FW_CAP_PICKER
    char version[32], idf[32], date[16], time[16];
    const char *state;      // "confirmed", "on trial", "rolled back", ... or ""
} fw_slot_t;

typedef enum { FW_IDLE, FW_SCANNING, FW_WRITING, FW_SWITCHING, FW_DONE, FW_FAILED } fw_phase_t;

typedef struct {
    fw_phase_t phase;
    uint32_t done, total;   // bytes written, while FW_WRITING
    char msg[112];          // result or error (FW_DONE, FW_FAILED)
    uint32_t scan_gen;      // counts finished scans
} fw_progress_t;

// Running and other slot as the last scan read them (flash reads stay in the
// job task). Cheap; any task.
void fw_slots(fw_slot_t *running, fw_slot_t *other);

// Background jobs, one at a time (ESP_ERR_INVALID_STATE while one runs). The
// scan mounts or remounts the card as needed. Install and boot-other restart
// the Tab5 when they succeed.
esp_err_t fw_scan_start(void);
esp_err_t fw_install_start(const char *path);
esp_err_t fw_boot_other_start(void);

void fw_progress(fw_progress_t *out);
int fw_files(fw_file_t *out, int max); // copy of the last scan's results

// Logs the boot slot and, after ms, confirms the running image if it is on
// trial. Call once the screen is up.
void fw_confirm_later(uint32_t ms);
