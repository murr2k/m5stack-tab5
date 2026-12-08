// Commands on the USB console, one per line. Lines that are not a command
// (typing in a serial monitor) are ignored. The console does not echo input.
//
//   tailnet-key <key>                  tailnet_receive_key(); tools/tailnet_key.py
//   sd-ls [dir]                        "@sd f <size> <name>" or "@sd d - <name>" per
//                                      entry, then "@sd end <count>"
//   sd-put <path> <size> <crc32 hex>   "@sd ready <chunk>"; the host sends up to
//                                      <chunk> bytes and waits for
//                                      "@sd ok <bytes so far>", and so on; then
//                                      "@sd done <size> <crc32>"
//   sd-rm <path>                       "@sd done"
//
// Paths are relative to the card's root. Any sd- command can answer
// "@sd error <why>" instead. Replies are written on a line of their own, so
// a host tool finds them among the log lines; tools/sdcard.py drives them.
//
// Lines are read without the USB-Serial-JTAG driver, as the console runs
// normally: a read takes what the 64-byte RX FIFO holds and never blocks, and
// while the FIFO is full the host's packets are NAKed and resent. That is too
// slow for a file, so sd-put installs the driver for the transfer and
// uninstalls it afterwards. The driver's RX interrupt drops what does not fit
// its ring buffer, hence the acknowledged chunks, each at most half the ring.

#include "console.h"

#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <stdarg.h>
#include <stdio.h>
#include <string.h>
#include <sys/param.h>
#include <sys/stat.h>
#include <unistd.h>
#include "driver/usb_serial_jtag.h"
#include "driver/usb_serial_jtag_vfs.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_rom_crc.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "sdcard.h"
#include "tailnet.h"

static const char *TAG = "console";

#define LINE_LEN 256
#define PATH_LEN 100          // below the mount point (the picker keeps 128 with it)
#define PUT_MAX (64u << 20)   // a sanity limit; app images are at most 10 MB
// Bytes in flight per acknowledgement, largest first. The driver's RX ring is
// twice that, in internal RAM and only while a transfer runs; a smaller one is
// tried when internal RAM is fragmented.
static const size_t CHUNKS[] = {4096, 2048, 1024};
// PSRAM, cache-line aligned: the P4's SDMMC DMA reads PSRAM directly, so a
// transfer needs no large block of internal RAM. A multiple of every chunk.
#define WBUF 65536
#define GAP_MS 5000           // a transfer gives up after this long without data
#define STACK 6144

// A reply on a line of its own: the leading line end separates it from a log
// line another task may be half way through. One write() call, which the
// console VFS does not interleave with other writes.
static void reply(const char *fmt, ...)
{
    char buf[200];
    buf[0] = '\n';
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(buf + 1, sizeof(buf) - 2, fmt, ap);
    va_end(ap);
    if (n < 0) {
        return;
    }
    size_t len = 1 + MIN((size_t)n, sizeof(buf) - 3);
    buf[len++] = '\n';
    fflush(stdout);
    write(STDOUT_FILENO, buf, len);
}

// Relative, letters, digits and ._- only, no empty, "." or ".." parts.
static bool path_ok(const char *p)
{
    size_t len = strlen(p);
    if (len == 0 || len > PATH_LEN) {
        return false;
    }
    for (const char *s = p; *s; s++) {
        if (!isalnum((unsigned char)*s) && !strchr("._-/", *s)) {
            return false;
        }
    }
    for (const char *s = p;;) {
        const char *e = strchr(s, '/');
        size_t n = e ? (size_t)(e - s) : strlen(s);
        if (n == 0 || (n == 1 && s[0] == '.') || (n == 2 && s[0] == '.' && s[1] == '.')) {
            return false;
        }
        if (!e) {
            return true;
        }
        s = e + 1;
    }
}

// Under sdcard_lock(). Mounts a card inserted (or swapped) since boot.
static bool card_ready(void)
{
    sdcard_info_t info;
    sdcard_check();
    sdcard_get(&info);
    if (info.mounted && !info.error) {
        return true;
    }
    if (sdcard_mount() != ESP_OK) {
        return false;
    }
    sdcard_get(&info);
    return info.mounted;
}

// Creates the folders above a full path (FAT has no mkdir -p).
static bool make_parents(char *full)
{
    for (char *s = full + strlen(SDCARD_MOUNT) + 1; (s = strchr(s, '/')) != NULL; s++) {
        *s = '\0';
        int r = mkdir(full, 0775);
        int e = errno;
        *s = '/';
        if (r != 0 && e != EEXIST) {
            return false;
        }
    }
    return true;
}

static void cmd_ls(char *arg)
{
    char dir[sizeof(SDCARD_MOUNT) + PATH_LEN + 1];
    if (*arg && !path_ok(arg)) {
        reply("@sd error bad path");
        return;
    }
    snprintf(dir, sizeof(dir), "%s%s%s", SDCARD_MOUNT, *arg ? "/" : "", arg);
    sdcard_lock();
    if (!card_ready()) {
        sdcard_unlock();
        reply("@sd error no card");
        return;
    }
    DIR *d = opendir(dir);
    if (!d) {
        int e = errno;
        sdcard_unlock();
        reply("@sd error %s", strerror(e));
        return;
    }
    int n = 0;
    struct dirent *de;
    while ((de = readdir(d)) != NULL) {
        char p[sizeof(dir) + 1 + 256];
        struct stat st;
        snprintf(p, sizeof(p), "%s/%s", dir, de->d_name);
        if (de->d_type == DT_DIR) {
            reply("@sd d - %s", de->d_name);
        } else if (stat(p, &st) == 0) {
            reply("@sd f %ld %s", (long)st.st_size, de->d_name);
        }
        n++;
    }
    closedir(d);
    sdcard_unlock();
    reply("@sd end %d", n);
}

static void cmd_rm(char *arg)
{
    char p[sizeof(SDCARD_MOUNT) + PATH_LEN + 1];
    if (!path_ok(arg)) {
        reply("@sd error bad path");
        return;
    }
    snprintf(p, sizeof(p), "%s/%s", SDCARD_MOUNT, arg);
    sdcard_lock();
    int r = -1, e = ENODEV;
    if (card_ready()) {
        r = remove(p);
        e = errno;
        sdcard_refresh();
    }
    sdcard_unlock();
    if (r == 0) {
        ESP_LOGI(TAG, "sd-rm %s", arg);
        reply("@sd done");
    } else {
        reply("@sd error %s", strerror(e));
    }
}

// Receives exactly size bytes in acknowledged chunks into fd. Returns NULL or
// what went wrong. The driver is installed.
static const char *receive(int fd, uint8_t *wbuf, size_t chunk, size_t size, uint32_t *crc_out)
{
    uint32_t crc = 0;
    size_t got = 0, fill = 0;
    reply("@sd ready %u", (unsigned)chunk);
    while (got < size) {
        size_t want = MIN(chunk, size - got);
        for (size_t have = 0; have < want;) {
            int n = usb_serial_jtag_read_bytes(wbuf + fill + have, want - have, pdMS_TO_TICKS(GAP_MS));
            if (n <= 0) {
                return "timed out";
            }
            have += (size_t)n;
        }
        crc = esp_rom_crc32_le(crc, wbuf + fill, want);
        fill += want;
        got += want;
        if (fill == WBUF || got == size) {
            if (write(fd, wbuf, fill) != (ssize_t)fill) {
                sdcard_note_error();
                return "write failed";
            }
            fill = 0;
        }
        reply("@sd ok %u", (unsigned)got);
    }
    *crc_out = crc;
    return NULL;
}

static void cmd_put(char *arg)
{
    char *save = NULL;
    char *path = strtok_r(arg, " ", &save);
    char *size_s = strtok_r(NULL, " ", &save);
    char *crc_s = strtok_r(NULL, " ", &save);
    char *end1 = NULL, *end2 = NULL;
    unsigned long size = size_s ? strtoul(size_s, &end1, 10) : 0;
    unsigned long crc_want = crc_s ? strtoul(crc_s, &end2, 16) : 0;
    if (!path || !size_s || !crc_s || strtok_r(NULL, " ", &save) || *end1 || *end2 || !path_ok(path) ||
        size > PUT_MAX) {
        reply("@sd error usage: sd-put <path> <size> <crc32 hex>");
        return;
    }
    char full[sizeof(SDCARD_MOUNT) + PATH_LEN + 1];
    char part[sizeof(full) + 5];
    snprintf(full, sizeof(full), "%s/%s", SDCARD_MOUNT, path);
    snprintf(part, sizeof(part), "%s.part", full);

    uint8_t *wbuf = heap_caps_malloc(WBUF, MALLOC_CAP_SPIRAM | MALLOC_CAP_DMA | MALLOC_CAP_CACHE_ALIGNED);
    if (!wbuf) {
        reply("@sd error out of memory (PSRAM)");
        return;
    }
    int64_t t0 = esp_timer_get_time();
    const char *err = NULL;
    int fd = -1;
    sdcard_info_t info = {0};
    sdcard_lock(); // held for the transfer: no unmount under an open file
    bool ready = card_ready();
    sdcard_get(&info);
    if (!ready) {
        err = "no card";
    } else if (info.free < (uint64_t)size + 65536) {
        err = "card full";
    } else if (!make_parents(full)) {
        err = "cannot create the folder";
    } else if ((fd = open(part, O_WRONLY | O_CREAT | O_TRUNC, 0664)) < 0) {
        err = "cannot create the file";
    }

    // No stdio buffer between wbuf and FatFs: whole sectors go to the card
    // straight from it.
    bool driver = false;
    uint32_t crc = 0;
    if (!err) {
        for (size_t i = 0; i < sizeof(CHUNKS) / sizeof(CHUNKS[0]) && !driver; i++) {
            usb_serial_jtag_driver_config_t cfg = {.rx_buffer_size = 2 * CHUNKS[i], .tx_buffer_size = 1024};
            if (usb_serial_jtag_driver_install(&cfg) == ESP_OK) {
                driver = true;
                usb_serial_jtag_vfs_use_driver(); // the driver owns the FIFOs now
                err = receive(fd, wbuf, CHUNKS[i], size, &crc);
            }
        }
        if (!driver) {
            err = "no internal RAM for the USB driver";
        }
    }
    if (fd >= 0) {
        bool ok = fsync(fd) == 0;
        ok = close(fd) == 0 && ok;
        if (!err && !ok) {
            sdcard_note_error();
            err = "write failed";
        }
        if (!err && crc != crc_want) {
            err = "checksum mismatch";
        }
        if (!err) {
            remove(full); // FAT will not rename over a file
            if (rename(part, full) != 0) {
                err = "rename failed";
            }
        }
        if (err) {
            remove(part);
        }
        sdcard_refresh();
    }
    sdcard_unlock();
    heap_caps_free(wbuf);

    if (driver) {
        if (err) {
            // The host stops at the next acknowledgement; drop what is in flight.
            uint8_t junk[64];
            while (usb_serial_jtag_read_bytes(junk, sizeof(junk), pdMS_TO_TICKS(200)) > 0) {
            }
        }
        usb_serial_jtag_wait_tx_done(pdMS_TO_TICKS(100));
        usb_serial_jtag_vfs_use_nonblocking();
        usb_serial_jtag_wait_tx_done(pdMS_TO_TICKS(100));
        usb_serial_jtag_driver_uninstall();
    }
    // Only now, back on the polled console: the host may send the next
    // command as soon as it reads this.
    unsigned ms = (unsigned)((esp_timer_get_time() - t0) / 1000);
    unsigned ifree = (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL);
    unsigned iblock = (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL);
    if (err) {
        ESP_LOGW(TAG, "sd-put %s: %s (internal RAM %u free, largest block %u)", path, err, ifree, iblock);
        reply("@sd error %s", err);
    } else {
        ESP_LOGI(TAG, "sd-put %s: %lu bytes in %u ms; internal RAM %u free, largest block %u; "
                      "console stack %u bytes never used",
                 path, size, ms, ifree, iblock, (unsigned)uxTaskGetStackHighWaterMark(NULL));
        reply("@sd done %lu %08lx", size, (unsigned long)crc);
    }
}

// The command word, then a space or the end; returns its argument.
static char *match(char *line, const char *cmd)
{
    size_t n = strlen(cmd);
    if (strncmp(line, cmd, n) != 0 || (line[n] != '\0' && line[n] != ' ')) {
        return NULL;
    }
    char *arg = line + n;
    while (*arg == ' ') {
        arg++;
    }
    return arg;
}

static void dispatch(char *line, size_t len)
{
    char *arg;
    if ((arg = match(line, "tailnet-key")) != NULL) {
        tailnet_receive_key(arg, len - (size_t)(arg - line));
    } else if ((arg = match(line, "sd-ls")) != NULL) {
        cmd_ls(arg);
    } else if ((arg = match(line, "sd-put")) != NULL) {
        cmd_put(arg);
    } else if ((arg = match(line, "sd-rm")) != NULL) {
        cmd_rm(arg);
    }
}

static void console_task(void *arg)
{
    (void)arg;
    char line[LINE_LEN];
    char buf[64];
    size_t len = 0;
    bool overflow = false;
    for (;;) {
        ssize_t n = read(STDIN_FILENO, buf, sizeof(buf));
        if (n <= 0) {
            vTaskDelay(pdMS_TO_TICKS(100));
            continue;
        }
        for (ssize_t i = 0; i < n; i++) {
            char c = buf[i];
            if (c == '\r' || c == '\n') {
                line[len] = '\0';
                if (!overflow && len > 0) {
                    dispatch(line, len);
                }
                memset(line, 0, sizeof(line)); // it may have held a key
                len = 0;
                overflow = false;
            } else if (len < sizeof(line) - 1) {
                line[len++] = c;
            } else {
                overflow = true; // dropped whole, up to the next line end
            }
        }
        memset(buf, 0, sizeof(buf));
    }
}

void console_start(void)
{
    if (xTaskCreate(console_task, "console", STACK, NULL, 2, NULL) != pdPASS) {
        ESP_LOGE(TAG, "console task not started");
    }
}
