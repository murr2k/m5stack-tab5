#include "fwupdate.h"

#include <dirent.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>

#include "esp_app_desc.h"
#include "esp_app_format.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_ota_ops.h"
#include "esp_partition.h"
#include "esp_system.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "hal/efuse_hal.h"

#include "sdcard.h"

static const char *TAG = "fwupdate";

// Internal, DMA-capable: SD reads land here, flash writes read it. Largest
// first; internal RAM is often too fragmented for 16 KB in one piece.
static const size_t CHUNKS[] = {16384, 8192, 4096};
#define JOB_STACK 8192   // internal: the jobs write flash, which a PSRAM stack must not

static portMUX_TYPE s_lock = portMUX_INITIALIZER_UNLOCKED;
static fw_progress_t s_prog; // under s_lock
static bool s_busy;          // under s_lock: a job runs (or a restart is pending)

static StaticSemaphore_t s_res_buf;
static SemaphoreHandle_t s_res; // guards the scan results below
static fw_file_t *s_files;      // PSRAM, FW_MAX_FILES
static int s_nfiles;
static fw_slot_t s_run, s_other;

static char s_install_path[128]; // set before the install job starts

__attribute__((constructor)) static void make_lock(void)
{
    s_res = xSemaphoreCreateMutexStatic(&s_res_buf);
}

// ---------------------------------------------------------------- job state

static void finish(fw_phase_t ph, bool keep_busy, const char *fmt, ...)
{
    char msg[sizeof(s_prog.msg)] = "";
    if (fmt) {
        va_list ap;
        va_start(ap, fmt);
        vsnprintf(msg, sizeof(msg), fmt, ap);
        va_end(ap);
    }
    taskENTER_CRITICAL(&s_lock);
    s_prog.phase = ph;
    memcpy(s_prog.msg, msg, sizeof(msg));
    s_busy = keep_busy;
    taskEXIT_CRITICAL(&s_lock);
}

static void set_written(uint32_t done, uint32_t total)
{
    taskENTER_CRITICAL(&s_lock);
    s_prog.done = done;
    s_prog.total = total;
    taskEXIT_CRITICAL(&s_lock);
}

static esp_err_t start_job(TaskFunction_t fn, const char *name, fw_phase_t ph)
{
    taskENTER_CRITICAL(&s_lock);
    if (s_busy) {
        taskEXIT_CRITICAL(&s_lock);
        return ESP_ERR_INVALID_STATE;
    }
    s_busy = true;
    s_prog.phase = ph;
    s_prog.done = s_prog.total = 0;
    s_prog.msg[0] = '\0';
    taskEXIT_CRITICAL(&s_lock);
    if (xTaskCreate(fn, name, JOB_STACK, NULL, 2, NULL) != pdPASS) {
        finish(FW_FAILED, false, "Out of memory");
        return ESP_ERR_NO_MEM;
    }
    return ESP_OK;
}

void fw_progress(fw_progress_t *out)
{
    taskENTER_CRITICAL(&s_lock);
    *out = s_prog;
    taskEXIT_CRITICAL(&s_lock);
}

int fw_files(fw_file_t *out, int max)
{
    xSemaphoreTake(s_res, portMAX_DELAY);
    int n = s_nfiles < max ? s_nfiles : max;
    if (n > 0) {
        memcpy(out, s_files, n * sizeof(*out));
    }
    xSemaphoreGive(s_res);
    return n;
}

void fw_slots(fw_slot_t *running, fw_slot_t *other)
{
    xSemaphoreTake(s_res, portMAX_DELAY);
    *running = s_run;
    *other = s_other;
    xSemaphoreGive(s_res);
}

// ---------------------------------------------------------------- slots

static char slot_letter(const esp_partition_t *p)
{
    if (p && p->subtype >= ESP_PARTITION_SUBTYPE_APP_OTA_MIN && p->subtype < ESP_PARTITION_SUBTYPE_APP_OTA_MAX) {
        return 'A' + (p->subtype - ESP_PARTITION_SUBTYPE_APP_OTA_MIN);
    }
    return '?';
}

static const char *state_name(esp_ota_img_states_t st)
{
    switch (st) {
    case ESP_OTA_IMG_NEW: return "new";
    case ESP_OTA_IMG_PENDING_VERIFY: return "on trial";
    case ESP_OTA_IMG_VALID: return "confirmed";
    case ESP_OTA_IMG_INVALID: return "invalid";
    case ESP_OTA_IMG_ABORTED: return "rolled back";
    default: return ""; // UNDEFINED: flashed over USB
    }
}

#define COPY(dst, src) snprintf((dst), sizeof(dst), "%.*s", (int)sizeof(src), (src))

// This image's own marker. The linker puts .rodata_custom_desc right after
// esp_app_desc_t, at the start of the first segment. volatile: confirm_task
// reads it, so it is referenced and survives --gc-sections.
static const volatile fw_desc_t s_desc __attribute__((section(".rodata_custom_desc"), used)) = {
    .magic = FW_DESC_MAGIC,
    .caps = FW_CAP_PICKER,
};
#define FW_DESC_OFFSET (sizeof(esp_image_header_t) + sizeof(esp_image_segment_header_t) + sizeof(esp_app_desc_t))

static bool has_picker(const fw_desc_t *d)
{
    return d->magic == FW_DESC_MAGIC && (d->caps & FW_CAP_PICKER);
}

static void read_slot(const esp_partition_t *p, fw_slot_t *s)
{
    memset(s, 0, sizeof(*s));
    s->state = "";
    s->label = slot_letter(p);
    if (!p) {
        return;
    }
    esp_app_desc_t d;
    if (esp_ota_get_partition_description(p, &d) == ESP_OK) {
        s->present = true;
        COPY(s->version, d.version);
        COPY(s->idf, d.idf_ver);
        COPY(s->date, d.date);
        COPY(s->time, d.time);
        fw_desc_t fd;
        s->picker = esp_partition_read(p, FW_DESC_OFFSET, &fd, sizeof(fd)) == ESP_OK && has_picker(&fd);
    }
    esp_ota_img_states_t st;
    if (esp_ota_get_state_partition(p, &st) == ESP_OK) {
        s->state = state_name(st);
    }
}

// ---------------------------------------------------------------- scan

static void examine(const char *path, fw_file_t *f, const esp_app_desc_t *run, const esp_partition_t *slot)
{
    memset(f, 0, sizeof(*f));
    strlcpy(f->path, path, sizeof(f->path));
    strlcpy(f->name, path + strlen(SDCARD_MOUNT) + 1, sizeof(f->name));

    uint8_t buf[FW_DESC_OFFSET + sizeof(fw_desc_t)];
    struct stat st;
    FILE *fp = fopen(path, "rb");
    size_t n = 0;
    if (fp) {
        n = fread(buf, 1, sizeof(buf), fp);
        if (fstat(fileno(fp), &st) == 0) {
            f->size = st.st_size;
        }
        fclose(fp);
    }
    if (!fp || n < sizeof(buf)) {
        strlcpy(f->why, fp ? "Too short for an app image" : "Cannot be read", sizeof(f->why));
        return;
    }
    esp_image_header_t ih;
    esp_app_desc_t ad;
    fw_desc_t fd;
    memcpy(&ih, buf, sizeof(ih));
    memcpy(&ad, buf + sizeof(ih) + sizeof(esp_image_segment_header_t), sizeof(ad));
    memcpy(&fd, buf + FW_DESC_OFFSET, sizeof(fd));
    f->picker = has_picker(&fd);
    if (ih.magic != ESP_IMAGE_HEADER_MAGIC) {
        strlcpy(f->why, "Not an app image", sizeof(f->why));
        return;
    }
    if (ad.magic_word != ESP_APP_DESC_MAGIC_WORD) {
        strlcpy(f->why, "No app description", sizeof(f->why));
        return;
    }
    COPY(f->project, ad.project_name);
    COPY(f->version, ad.version);
    COPY(f->idf, ad.idf_ver);
    COPY(f->date, ad.date);
    COPY(f->time, ad.time);

    uint16_t rev = efuse_hal_chip_revision(); // major * 100 + minor, as in the header
    if (ih.chip_id != CONFIG_IDF_FIRMWARE_CHIP_ID) {
        strlcpy(f->why, "Built for another chip", sizeof(f->why));
    } else if (rev < ih.min_chip_rev_full) {
        snprintf(f->why, sizeof(f->why), "Needs chip rev v%u.%u or later (this is v%u.%u)",
                 ih.min_chip_rev_full / 100, ih.min_chip_rev_full % 100, rev / 100, rev % 100);
    } else if (rev > ih.max_chip_rev_full) {
        snprintf(f->why, sizeof(f->why), "Only for chip rev up to v%u.%u",
                 ih.max_chip_rev_full / 100, ih.max_chip_rev_full % 100);
    } else if (!slot || f->size > slot->size) {
        strlcpy(f->why, "Too big for a slot", sizeof(f->why));
    } else if (strncmp(ad.project_name, run->project_name, sizeof(ad.project_name)) != 0) {
        // Only images of this project: see "Only flash images we built" in CLAUDE.md.
        snprintf(f->why, sizeof(f->why), "Another project (%s)", f->project);
    } else {
        f->ok = true;
        f->running = memcmp(ad.app_elf_sha256, run->app_elf_sha256, sizeof(ad.app_elf_sha256)) == 0;
    }
}

static int scan_dir(const char *dir, fw_file_t *out, int n, const esp_app_desc_t *run,
                    const esp_partition_t *slot)
{
    DIR *d = opendir(dir);
    if (!d) {
        return n;
    }
    struct dirent *e;
    while (n < FW_MAX_FILES && (e = readdir(d)) != NULL) {
        const char *nm = e->d_name;
        size_t len = strlen(nm);
        // Skip folders, hidden files and macOS "._" companions.
        if (e->d_type == DT_DIR || nm[0] == '.' || len < 5 || strcasecmp(nm + len - 4, ".bin") != 0) {
            continue;
        }
        char path[sizeof(out->path)];
        if (snprintf(path, sizeof(path), "%s/%s", dir, nm) >= (int)sizeof(path)) {
            ESP_LOGW(TAG, "skipping %s: path too long", nm);
            continue;
        }
        examine(path, &out[n++], run, slot);
    }
    closedir(d);
    return n;
}

static int by_name(const void *a, const void *b)
{
    return strcasecmp(((const fw_file_t *)a)->name, ((const fw_file_t *)b)->name);
}

static void scan_job(void *arg)
{
    (void)arg;
    fw_file_t *tmp = heap_caps_calloc(FW_MAX_FILES, sizeof(fw_file_t), MALLOC_CAP_SPIRAM);
    fw_slot_t run_s, other_s;
    const esp_partition_t *other = esp_ota_get_next_update_partition(NULL);
    read_slot(esp_ota_get_running_partition(), &run_s);
    read_slot(other, &other_s);

    int n = 0;
    sdcard_check(); // a swapped card fails CMD13 and is mounted afresh
    esp_err_t err = tmp ? sdcard_mount() : ESP_ERR_NO_MEM;
    if (err == ESP_OK) {
        sdcard_lock();
        const esp_app_desc_t *run = esp_app_get_description();
        n = scan_dir(SDCARD_MOUNT FW_DIR, tmp, n, run, other);
        n = scan_dir(SDCARD_MOUNT, tmp, n, run, other);
        sdcard_unlock();
        qsort(tmp, n, sizeof(*tmp), by_name);
    }

    xSemaphoreTake(s_res, portMAX_DELAY);
    free(s_files);
    s_files = tmp;
    s_nfiles = n;
    s_run = run_s;
    s_other = other_s;
    xSemaphoreGive(s_res);

    ESP_LOGI(TAG, "scan: %d image%s on the card%s", n, n == 1 ? "" : "s", err == ESP_OK ? "" : " (no card)");
    taskENTER_CRITICAL(&s_lock);
    s_prog.scan_gen++;
    taskEXIT_CRITICAL(&s_lock);
    if (err == ESP_OK) {
        finish(FW_IDLE, false, NULL);
    } else {
        finish(FW_FAILED, false, err == ESP_ERR_NO_MEM ? "Out of memory" : "No SD card");
    }
    vTaskDelete(NULL);
}

esp_err_t fw_scan_start(void)
{
    return start_job(scan_job, "fw_scan", FW_SCANNING);
}

// ---------------------------------------------------------------- install

static void install_job(void *arg)
{
    (void)arg;
    const esp_partition_t *part = esp_ota_get_next_update_partition(NULL);
    char slot = slot_letter(part);
    uint8_t *buf = NULL;
    size_t chunk = 0;
    for (size_t i = 0; i < sizeof(CHUNKS) / sizeof(CHUNKS[0]) && !buf; i++) {
        buf = heap_caps_malloc(CHUNKS[i], MALLOC_CAP_INTERNAL | MALLOC_CAP_DMA);
        chunk = CHUNKS[i];
    }
    esp_ota_handle_t h = 0;
    bool begun = false;
    FILE *f = NULL;
    char msg[sizeof(s_prog.msg)] = "";
    esp_err_t err;

    sdcard_lock();
    if (!part || !buf) {
        strlcpy(msg, part ? "Out of memory" : "No OTA slot (old partition table?)", sizeof(msg));
        goto fail;
    }
    struct stat st;
    f = fopen(s_install_path, "rb");
    if (!f || fstat(fileno(f), &st) != 0) {
        strlcpy(msg, "Cannot open the file", sizeof(msg));
        goto fail;
    }
    set_written(0, st.st_size);
    err = esp_ota_begin(part, OTA_WITH_SEQUENTIAL_WRITES, &h);
    if (err == ESP_ERR_OTA_ROLLBACK_INVALID_STATE) {
        strlcpy(msg, "This image is still on trial; try again once it has confirmed itself", sizeof(msg));
        goto fail;
    } else if (err != ESP_OK) {
        snprintf(msg, sizeof(msg), "Cannot start the update (%s)", esp_err_to_name(err));
        goto fail;
    }
    begun = true;
    ESP_LOGI(TAG, "writing %s (%ld bytes) to slot %c (%s at 0x%lx)", s_install_path, (long)st.st_size,
             slot, part->label, (unsigned long)part->address);
    int64_t t0 = esp_timer_get_time();
    uint32_t done = 0;
    size_t n;
    while ((n = fread(buf, 1, chunk, f)) > 0) {
        err = esp_ota_write(h, buf, n);
        if (err != ESP_OK) {
            snprintf(msg, sizeof(msg), "Write failed at %lu bytes (%s)", (unsigned long)done, esp_err_to_name(err));
            goto fail;
        }
        done += n;
        set_written(done, st.st_size);
    }
    if (ferror(f) || done != (uint32_t)st.st_size) {
        sdcard_note_error();
        strlcpy(msg, "Card read error", sizeof(msg));
        goto fail;
    }
    fclose(f);
    f = NULL;
    sdcard_unlock();

    free(buf);
    err = esp_ota_end(h); // frees the handle either way
    if (err == ESP_OK) {
        err = esp_ota_set_boot_partition(part);
    }
    if (err == ESP_OK) {
        ESP_LOGI(TAG, "slot %c written and verified in %lld ms; restarting into it",
                 slot, (long long)((esp_timer_get_time() - t0) / 1000));
        finish(FW_DONE, true, "Installed in slot %c. Restarting...", slot);
        vTaskDelay(pdMS_TO_TICKS(1500));
        esp_restart();
    }
    snprintf(msg, sizeof(msg), "%s (%s); nothing changed",
             err == ESP_ERR_OTA_VALIDATE_FAILED ? "The image failed verification" : "Cannot finish",
             esp_err_to_name(err));
    ESP_LOGE(TAG, "install failed: %s", msg);
    finish(FW_FAILED, false, "%s", msg);
    vTaskDelete(NULL);
    return;

fail:
    if (begun) {
        esp_ota_abort(h);
    }
    if (f) {
        fclose(f);
    }
    sdcard_unlock();
    free(buf);
    ESP_LOGE(TAG, "install failed: %s", msg);
    finish(FW_FAILED, false, "%s", msg);
    vTaskDelete(NULL);
}

esp_err_t fw_install_start(const char *path)
{
    taskENTER_CRITICAL(&s_lock);
    bool busy = s_busy;
    taskEXIT_CRITICAL(&s_lock);
    if (busy) {
        return ESP_ERR_INVALID_STATE;
    }
    // Only this (LVGL) task starts jobs, so the path cannot change under a
    // running install.
    strlcpy(s_install_path, path, sizeof(s_install_path));
    return start_job(install_job, "fw_install", FW_WRITING);
}

// ---------------------------------------------------------------- other slot

static void boot_other_job(void *arg)
{
    (void)arg;
    const esp_partition_t *part = esp_ota_get_next_update_partition(NULL);
    // Verifies the whole image (header, checksum, SHA-256) before switching.
    esp_err_t err = part ? esp_ota_set_boot_partition(part) : ESP_ERR_NOT_FOUND;
    if (err == ESP_OK) {
        ESP_LOGI(TAG, "boot slot set to %c; restarting", slot_letter(part));
        finish(FW_DONE, true, "Restarting into slot %c...", slot_letter(part));
        vTaskDelay(pdMS_TO_TICKS(1000));
        esp_restart();
    }
    ESP_LOGE(TAG, "slot %c not bootable (%s)", slot_letter(part), esp_err_to_name(err));
    finish(FW_FAILED, false, "Slot %c holds no valid image (%s)", slot_letter(part), esp_err_to_name(err));
    vTaskDelete(NULL);
}

esp_err_t fw_boot_other_start(void)
{
    return start_job(boot_other_job, "fw_boot", FW_SWITCHING);
}

// ---------------------------------------------------------------- confirm

static void confirm_task(void *arg)
{
    uint32_t ms = (uint32_t)(uintptr_t)arg;
    const esp_partition_t *run = esp_ota_get_running_partition();
    const esp_partition_t *bad = esp_ota_get_last_invalid_partition();
    esp_ota_img_states_t st = ESP_OTA_IMG_UNDEFINED;
    bool trial = esp_ota_get_state_partition(run, &st) == ESP_OK && st == ESP_OTA_IMG_PENDING_VERIFY;
    ESP_LOGI(TAG, "running slot %c (%s at 0x%lx)%s", slot_letter(run), run->label,
             (unsigned long)run->address, trial ? ", on trial" : st == ESP_OTA_IMG_VALID ? ", confirmed" : "");
    if (bad) {
        ESP_LOGW(TAG, "slot %c holds a rolled-back image (it crashed or never confirmed itself)",
                 slot_letter(bad));
    }
    // The marker other pickers look for must sit where they look.
    fw_desc_t own = {.magic = s_desc.magic, .caps = s_desc.caps}, in_flash = {0};
    if (esp_partition_read(run, FW_DESC_OFFSET, &in_flash, sizeof(in_flash)) != ESP_OK ||
        memcmp(&own, &in_flash, sizeof(own)) != 0) {
        ESP_LOGE(TAG, "this image's picker marker is not at offset %u: pickers will warn it has none",
                 (unsigned)FW_DESC_OFFSET);
    }
    if (trial && ms) {
        vTaskDelay(pdMS_TO_TICKS(ms));
        esp_err_t err = esp_ota_mark_app_valid_cancel_rollback();
        if (err == ESP_OK) {
            ESP_LOGI(TAG, "slot %c confirmed after %lu s up", slot_letter(run), (unsigned long)(ms / 1000));
        } else {
            ESP_LOGE(TAG, "confirming slot %c failed (%s)", slot_letter(run), esp_err_to_name(err));
        }
    } else if (trial) {
        ESP_LOGW(TAG, "not confirming slot %c: the screen did not start", slot_letter(run));
    }
    vTaskDelete(NULL);
}

void fw_confirm_later(uint32_t ms)
{
    xTaskCreate(confirm_task, "fw_confirm", 3072, (void *)(uintptr_t)ms, 2, NULL);
}
