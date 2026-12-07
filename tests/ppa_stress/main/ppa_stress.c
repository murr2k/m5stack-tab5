/*
 * PPA SRM stress test for esp-idf#19462 on the M5Stack Tab5 (ESP32-P4 rev
 * v1.3, ST7121 MIPI-DSI panel, RGB565, three DPI frame buffers in PSRAM).
 *
 * Each case runs COPIES non-blocking SRM transfers of one geometry into the
 * frame buffer the DPI is scanning, the way firmware/main/disp_pipe.c does:
 * 90-degree rotations of an LVGL-style strip (up to 1280 x 24) and angle-0
 * frame-buffer-to-frame-buffer copies. A transfer that does not complete
 * within STALL_MS is a DIG-734 stall: the test prints the case, dumps the PPA
 * and 2D-DMA registers and halts (no esp_restart: a wedged 2D-DMA channel can
 * hang it). The host resets the chip over USB and sends "run <next case>".
 *
 * Console protocol (USB-Serial-JTAG), one line per event:
 *   PPA READY mode=<m> cases=<n>        then waits 3 s for "run <first>"
 *   PPA CASE k mode=<m> a=<deg> w=<w> h=<h> tail=<bits> stock=<safe|UNSAFE> ok=<n> max_us=<t>
 *   PPA STALL k mode=<m> a=<deg> w=<w> h=<h> tail=<bits> copy=<i>
 *   PPA DONE mode=<m> first=<k>
 * The mode is the esp_driver_ppa override's DIG-734 choice (Kconfig).
 */
#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "bsp/display.h"
#include "bsp/m5stack_tab5.h"
#include "bsp/touch.h"
#include "driver/ppa.h"
#include "driver/usb_serial_jtag.h"
#include "driver/usb_serial_jtag_vfs.h"
#include "esp_heap_caps.h"
#include "esp_lcd_mipi_dsi.h"
#include "esp_lcd_panel_ops.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "soc/reg_base.h"
#include "soc/soc.h"

#define PANEL_W  720
#define PANEL_H  1280
#define STRIP_W  1280
#define STRIP_H  24
#define COPIES   1000
#define STALL_MS 200

#if CONFIG_PPA_OVERRIDE_DIG734_ALWAYS
#define MODE "always"
#elif CONFIG_PPA_OVERRIDE_DIG734_LE
#define MODE "le"
#else
#define MODE "stock"
#endif

typedef struct {
    uint16_t angle;  // 90: strip -> frame buffer, 0: frame buffer -> frame buffer
    uint16_t w, h;   // input block, as passed in ppa_srm_oper_config_t.in
} test_case_t;

// Geometries from tools/dig734_tails.py: "unsafe" ones have a tail of exactly
// 1536 bits (rev < 3: 16x16 macro blocks, RGB565: 64-pixel width divisor),
// which the released v6.1.1 check (< FIFO depth) does not bypass. The rest
// are controls: full-width strips, the bench patterns, small tails, and
// transfers that fit in one unit.
static const test_case_t CASES[] = {
    // rotated strips: rows x (width % 16, or 16) == 96
    {90, 32, 6},    {90, 1280, 6},  {90, 28, 8},   {90, 1276, 8},
    {90, 24, 12},   {90, 1272, 12}, {90, 22, 16},  {90, 1270, 16},
    {90, 20, 24},   {90, 100, 24},  {90, 1268, 24},
    // rotated controls
    {90, 1280, 24}, {90, 160, 24},  {90, 160, 12}, {90, 30, 24},
    {90, 17, 24},   {90, 40, 4},    {90, 1280, 1},
    // repair copies: (w % 64, or 64) x (h % 16, or 16) == 96
    {0, 70, 16},    {0, 88, 4},     {0, 76, 8},    {0, 96, 3},
    {0, 720, 6},    {0, 720, 22},
    // repair controls
    {0, 720, 1280}, {0, 100, 100},  {0, 64, 16},
};
#define NCASES (sizeof(CASES) / sizeof(CASES[0]))

static ppa_client_handle_t s_srm;
static SemaphoreHandle_t s_done;
static uint16_t *s_strip;
static uint8_t *s_fb[3];
static size_t s_fb_size;

static IRAM_ATTR bool on_done(ppa_client_handle_t client, ppa_event_data_t *ev, void *ctx)
{
    (void)client;
    (void)ev;
    (void)ctx;
    BaseType_t woken = pdFALSE;
    xSemaphoreGiveFromISR(s_done, &woken);
    return woken == pdTRUE;
}

// Same rule as v6.1.1 ppa_srm.c on rev < 3, RGB565 out, scale 1.
static void tail(const test_case_t *c, uint32_t *bits, bool *unsafe)
{
    uint32_t bw = c->angle == 90 ? c->h : c->w;
    uint32_t bh = c->angle == 90 ? c->w : c->h;
    uint32_t w_left = bw % 64 ? bw % 64 : 64;
    uint32_t h_left = bh % 16 ? bh % 16 : 16;
    bool multi = bw > 64 || bh > 16;
    *bits = w_left * h_left * 16;
    *unsafe = multi && *bits == 12 * 128;
}

static void dump(const char *name, uint32_t base, uint32_t len)
{
    for (uint32_t off = 0; off < len; off += 32) {
        uint32_t v[8];
        bool any = false;
        for (int i = 0; i < 8; i++) {
            v[i] = REG_READ(base + off + 4 * i);
            any |= v[i] != 0;
        }
        if (any) {
            printf("PPA REG %s+%03" PRIx32 ": %08" PRIx32 " %08" PRIx32 " %08" PRIx32 " %08" PRIx32
                   " %08" PRIx32 " %08" PRIx32 " %08" PRIx32 " %08" PRIx32 "\n",
                   name, off, v[0], v[1], v[2], v[3], v[4], v[5], v[6], v[7]);
        }
    }
}

static bool run_case(int k)
{
    const test_case_t *c = &CASES[k];
    uint32_t bits;
    bool unsafe;
    tail(c, &bits, &unsafe);
    uint32_t out_w = c->angle == 90 ? c->h : c->w;
    uint32_t out_h = c->angle == 90 ? c->w : c->h;
    int64_t max_us = 0;
    for (int i = 0; i < COPIES; i++) {
        // Vary the positions, as LVGL's dirty areas do.
        uint32_t ox = (uint32_t)(i * 7) % (PANEL_W - out_w + 1);
        uint32_t oy = (uint32_t)(i * 13) % (PANEL_H - out_h + 1);
        ppa_srm_oper_config_t op = {
            .out = {
                .buffer = s_fb[0],
                .buffer_size = s_fb_size,
                .pic_w = PANEL_W,
                .pic_h = PANEL_H,
                .block_offset_x = ox,
                .block_offset_y = oy,
                .srm_cm = PPA_SRM_COLOR_MODE_RGB565,
            },
            .scale_x = 1.0f,
            .scale_y = 1.0f,
            .mode = PPA_TRANS_MODE_NON_BLOCKING,
        };
        if (c->angle == 90) {
            op.in = (ppa_in_pic_blk_config_t){
                .buffer = s_strip, .pic_w = c->w, .pic_h = c->h,
                .block_w = c->w, .block_h = c->h,
                .srm_cm = PPA_SRM_COLOR_MODE_RGB565,
            };
            op.rotation_angle = PPA_SRM_ROTATION_ANGLE_90;
        } else {
            op.in = (ppa_in_pic_blk_config_t){
                .buffer = s_fb[1], .pic_w = PANEL_W, .pic_h = PANEL_H,
                .block_w = c->w, .block_h = c->h,
                .block_offset_x = (uint32_t)(i * 11) % (PANEL_W - c->w + 1),
                .block_offset_y = (uint32_t)(i * 5) % (PANEL_H - c->h + 1),
                .srm_cm = PPA_SRM_COLOR_MODE_RGB565,
            };
            op.rotation_angle = PPA_SRM_ROTATION_ANGLE_0;
        }
        int64_t t0 = esp_timer_get_time();
        esp_err_t err = ppa_do_scale_rotate_mirror(s_srm, &op);
        if (err != ESP_OK) {
            printf("PPA ERROR %d mode=%s copy=%d %s\n", k, MODE, i, esp_err_to_name(err));
            return false;
        }
        if (xSemaphoreTake(s_done, pdMS_TO_TICKS(STALL_MS)) != pdTRUE) {
            printf("PPA STALL %d mode=%s a=%u w=%u h=%u tail=%" PRIu32 " copy=%d\n", k, MODE, c->angle, c->w, c->h,
                   bits, i);
            dump("PPA", DR_REG_PPA_BASE, 0x100);
            dump("DMA2D", DR_REG_DMA2D_BASE, 0x800);
            fflush(stdout);
            return false;
        }
        int64_t dt = esp_timer_get_time() - t0;
        if (dt > max_us) {
            max_us = dt;
        }
    }
    printf("PPA CASE %d mode=%s a=%u w=%u h=%u tail=%" PRIu32 " stock=%s ok=%d max_us=%" PRId64 "\n", k, MODE,
           c->angle, c->w, c->h, bits, unsafe ? "UNSAFE" : "safe", COPIES, max_us);
    fflush(stdout);
    return true;
}

static int read_first_case(void)
{
    char line[24];
    size_t n = 0;
    int64_t end = esp_timer_get_time() + 3000000;
    while (esp_timer_get_time() < end) {
        uint8_t ch;
        if (usb_serial_jtag_read_bytes(&ch, 1, pdMS_TO_TICKS(50)) != 1) {
            continue;
        }
        if (ch == '\n' || ch == '\r') {
            line[n] = '\0';
            int first;
            if (sscanf(line, "run %d", &first) == 1 && first >= 0 && first <= (int)NCASES) {
                return first;
            }
            n = 0;
        } else if (n < sizeof(line) - 1) {
            line[n++] = (char)ch;
        }
    }
    return 0;
}

void app_main(void)
{
    usb_serial_jtag_driver_config_t ucfg = USB_SERIAL_JTAG_DRIVER_CONFIG_DEFAULT();
    ESP_ERROR_CHECK(usb_serial_jtag_driver_install(&ucfg));
    usb_serial_jtag_vfs_use_driver();

    // Panel bring-up as firmware/main/ui.c: release LCD_RST before the touch
    // probe and the board-version read (the ST7121 is a TDDI part).
    ESP_ERROR_CHECK(bsp_i2c_init());
    ESP_ERROR_CHECK(bsp_feature_enable(BSP_FEATURE_LCD, true));
    esp_lcd_touch_handle_t tp = NULL;
    bsp_touch_new(NULL, &tp);
    bsp_display_config_t dcfg = {
        // This unit's panel is the ST7121 (BSP board version 3): 965 Mbps.
        .dsi_bus = {.phy_clk_src = 0, .lane_bit_rate_mbps = 965},
    };
    esp_lcd_panel_handle_t panel = NULL;
    esp_lcd_panel_io_handle_t io = NULL;
    ESP_ERROR_CHECK(bsp_display_new(&dcfg, &panel, &io));
    ESP_ERROR_CHECK(esp_lcd_panel_disp_on_off(panel, true));
    ESP_ERROR_CHECK(esp_lcd_dpi_panel_get_frame_buffer(panel, 3, (void **)&s_fb[0], (void **)&s_fb[1],
                                                       (void **)&s_fb[2]));
    s_fb_size = PANEL_W * PANEL_H * 2;

    s_strip = heap_caps_aligned_calloc(128, STRIP_W * STRIP_H, 2, MALLOC_CAP_INTERNAL | MALLOC_CAP_DMA);
    ESP_ERROR_CHECK(s_strip ? ESP_OK : ESP_ERR_NO_MEM);
    for (int i = 0; i < STRIP_W * STRIP_H; i++) {
        s_strip[i] = (uint16_t)(i * 2654435761u >> 16);
    }

    const ppa_client_config_t pcfg = {.oper_type = PPA_OPERATION_SRM, .max_pending_trans_num = 1};
    ESP_ERROR_CHECK(ppa_register_client(&pcfg, &s_srm));
    s_done = xSemaphoreCreateBinary();
    const ppa_event_callbacks_t cbs = {.on_trans_done = on_done};
    ESP_ERROR_CHECK(ppa_client_register_event_callbacks(s_srm, &cbs));

    printf("PPA READY mode=%s cases=%u copies=%d\n", MODE, (unsigned)NCASES, COPIES);
    fflush(stdout);
    int first = read_first_case();
    for (int k = first; k < (int)NCASES; k++) {
        if (!run_case(k)) {
            for (;;) {
                printf("PPA HALT %d mode=%s (reset, then send 'run %d')\n", k, MODE, k + 1);
                fflush(stdout);
                vTaskDelay(pdMS_TO_TICKS(10000));
            }
        }
    }
    printf("PPA DONE mode=%s first=%d\n", MODE, first);
    fflush(stdout);
    for (;;) {
        vTaskDelay(portMAX_DELAY);
    }
}
