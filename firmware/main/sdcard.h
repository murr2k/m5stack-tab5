// microSD card: SDMMC slot 0, 4-bit (G39-G44), powered by on-chip LDO 4. The
// C6 link uses slot 1 of the same controller; IDF 6.1 and esp_hosted 3.1 only
// add and remove their own slot. There is no card-detect pin, so the card is
// mounted at boot and on request.
#pragma once

#include <stdbool.h>
#include <stdint.h>
#include "esp_err.h"
#include "sdkconfig.h"

#define SDCARD_MOUNT CONFIG_BSP_SD_MOUNT_POINT // "/sdcard"

typedef struct {
    bool mounted;
    bool error;           // a read or write failed since mounting (card pulled?)
    uint64_t total, free; // filesystem bytes
    char fs[8];           // "FAT32", "exFAT", "FAT16", "FAT12", or ""
    char name[8];         // card product name from its CID
} sdcard_info_t;

// Blocking: card init takes up to about a second without a card. Not from
// the LVGL task.
esp_err_t sdcard_mount(void);
void sdcard_unmount(void);

// Asks a mounted card for its status (CMD13). A card that was pulled or
// swapped fails it and is marked in error, so the next sdcard_mount()
// mounts afresh. Blocking, like mount.
void sdcard_check(void);

// Held around file I/O so mount and unmount never pull the volume from under
// a user. Recursive.
void sdcard_lock(void);
void sdcard_unlock(void);

// Re-reads free space (FAT32 keeps it in FSINFO, so this is quick).
void sdcard_refresh(void);

// Called by users of the card when an I/O call fails.
void sdcard_note_error(void);

// Cheap copy of the current state; any task.
void sdcard_get(sdcard_info_t *out);
