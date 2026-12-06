// LVGL display on the MIPI-DSI panel, built for the ESP32-P4's hardware:
// LVGL renders the landscape UI in small strips (internal RAM when there is
// room), the PPA rotates each strip by 90 degrees straight into one of three
// DPI frame buffers in PSRAM, and a finished frame is handed to the DSI DMA,
// which switches to it at the next frame boundary (vsync). No tearing, no CPU
// rotation, no full-frame copy; LVGL draws the next strip while the PPA
// rotates the previous one.
#pragma once

#include <stdint.h>
#include "esp_lcd_panel_ops.h"
#include "lvgl.h"

// Call after lvgl_port_init(); takes the LVGL lock itself. The panel must
// have been created with CONFIG_BSP_LCD_DPI_BUFFER_NUMS=3.
lv_display_t *disp_pipe_create(esp_lcd_panel_handle_t panel);

typedef struct {
    uint32_t frames;     // frames handed to the panel
    uint32_t repair_kpx; // pixels copied between frame buffers, thousands
    uint32_t repair_us;  // time spent on those copies
    uint32_t vwait_ms;   // time spent waiting for a free frame buffer
    uint32_t vsyncs;     // panel refreshes
} disp_pipe_stats_t;

// Totals since boot.
void disp_pipe_get_stats(disp_pipe_stats_t *out);
