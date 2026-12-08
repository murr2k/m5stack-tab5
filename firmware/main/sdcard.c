#include "sdcard.h"

#include <stdio.h>
#include <string.h>

#include "bsp/m5stack_tab5.h"
#include "esp_log.h"
#include "esp_vfs_fat.h"
#include "ff.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "sdmmc_cmd.h"

static const char *TAG = "sdcard";

static portMUX_TYPE s_lock = portMUX_INITIALIZER_UNLOCKED;
static sdcard_info_t s_info; // under s_lock
static bool s_tried;         // mount attempted: the BSP may still hold LDO 4

static StaticSemaphore_t s_mtx_buf;
static SemaphoreHandle_t s_mtx;

// Before app_main, so every user finds the lock made.
__attribute__((constructor)) static void make_lock(void)
{
    s_mtx = xSemaphoreCreateRecursiveMutexStatic(&s_mtx_buf);
}

void sdcard_lock(void)
{
    xSemaphoreTakeRecursive(s_mtx, portMAX_DELAY);
}

void sdcard_unlock(void)
{
    xSemaphoreGiveRecursive(s_mtx);
}

static void publish(const sdcard_info_t *in)
{
    taskENTER_CRITICAL(&s_lock);
    s_info = *in;
    taskEXIT_CRITICAL(&s_lock);
}

void sdcard_get(sdcard_info_t *out)
{
    taskENTER_CRITICAL(&s_lock);
    *out = s_info;
    taskEXIT_CRITICAL(&s_lock);
}

void sdcard_note_error(void)
{
    taskENTER_CRITICAL(&s_lock);
    bool first = s_info.mounted && !s_info.error;
    s_info.error = true;
    taskEXIT_CRITICAL(&s_lock);
    if (first) {
        ESP_LOGW(TAG, "I/O error: card removed or failing");
    }
}

static void refresh_locked(void)
{
    sdcard_info_t in;
    sdcard_get(&in);
    if (!in.mounted) {
        return;
    }
    uint64_t total = 0, free_b = 0;
    if (esp_vfs_fat_info(SDCARD_MOUNT, &total, &free_b) != ESP_OK) {
        sdcard_note_error();
        return;
    }
    // FAT type: the card is the only FAT volume, so drive 0. Only trusted
    // when its size matches what the VFS reported.
    const char *type = "";
    FATFS *fs;
    DWORD nclst;
#if FF_MAX_SS != FF_MIN_SS
#define SECTOR_BYTES(fs) ((fs)->ssize)
#else
#define SECTOR_BYTES(fs) FF_MAX_SS
#endif
    if (f_getfree("0:", &nclst, &fs) == FR_OK &&
            (uint64_t)(fs->n_fatent - 2) * fs->csize * SECTOR_BYTES(fs) == total) {
        type = fs->fs_type == FS_EXFAT ? "exFAT" : fs->fs_type == FS_FAT32 ? "FAT32"
               : fs->fs_type == FS_FAT16 ? "FAT16" : "FAT12";
    }
    taskENTER_CRITICAL(&s_lock);
    s_info.total = total;
    s_info.free = free_b;
    strlcpy(s_info.fs, type, sizeof(s_info.fs));
    taskEXIT_CRITICAL(&s_lock);
}

void sdcard_refresh(void)
{
    sdcard_lock();
    refresh_locked();
    sdcard_unlock();
}

static esp_err_t mount_locked(void)
{
    sdcard_info_t in;
    sdcard_get(&in);
    if (in.mounted && !in.error) {
        return ESP_OK;
    }
    if (s_tried) {
        // After a failed or stale mount: release the slot and LDO 4 first.
        bsp_sdcard_unmount();
    }
    s_tried = true;
    memset(&in, 0, sizeof(in));
    esp_err_t err = bsp_sdcard_mount();
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "no card mounted (%s)", esp_err_to_name(err));
        publish(&in);
        return err;
    }
    sdmmc_card_t *card = bsp_sdcard_get_handle();
    in.mounted = true;
    if (card) {
        snprintf(in.name, sizeof(in.name), "%.7s", card->cid.name);
    }
    publish(&in);
    refresh_locked();
    sdcard_get(&in);
    ESP_LOGI(TAG, "mounted %s at %s: %s, %.1f GB, %.1f GB free", in.name[0] ? in.name : "card",
             SDCARD_MOUNT, in.fs[0] ? in.fs : "FAT", in.total / 1e9, in.free / 1e9);
    return ESP_OK;
}

esp_err_t sdcard_mount(void)
{
    sdcard_lock();
    esp_err_t err = mount_locked();
    sdcard_unlock();
    return err;
}

void sdcard_check(void)
{
    sdcard_lock();
    sdcard_info_t in;
    sdcard_get(&in);
    sdmmc_card_t *card = bsp_sdcard_get_handle();
    if (in.mounted && !in.error && card) {
        esp_err_t err = sdmmc_get_status(card);
        if (err != ESP_OK) {
            ESP_LOGW(TAG, "card not answering (%s)", esp_err_to_name(err));
            sdcard_note_error();
        }
    }
    sdcard_unlock();
}

void sdcard_unmount(void)
{
    sdcard_lock();
    sdcard_info_t in;
    sdcard_get(&in);
    if (in.mounted) {
        bsp_sdcard_unmount();
        s_tried = false;
        ESP_LOGI(TAG, "unmounted");
    }
    memset(&in, 0, sizeof(in));
    publish(&in);
    sdcard_unlock();
}
