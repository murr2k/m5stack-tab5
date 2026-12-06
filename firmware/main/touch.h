// Interrupt-driven touch input for the ST7121 panel (ST7123 protocol, I2C
// 0x55, TP_INT on G23), in place of the BSP's LVGL input device: a task wakes
// on the touch interrupt, reads the controller over I2C until the finger lifts,
// then sleeps on the interrupt again. LVGL's read callback only copies the
// latest sample, so no I2C runs under the LVGL lock and none at all while the
// screen is not touched.
#pragma once

#include <stdint.h>
#include "lvgl.h"

// Firmware version byte of the ST712x controller (1 = ST7121 panel, 3 =
// ST7123), or -1 if there is none (GT911 panel). Needs the controller powered
// (bsp_touch_new()).
int touch_fw_version(void);

// Call with the LVGL lock held, after bsp_touch_new(). Creates the LVGL input
// device and returns it, or NULL if there is no ST712x controller.
lv_indev_t *touch_start(lv_display_t *disp);

// Totals since boot, for diagnostics: interrupt edges, I2C reads, read errors.
void touch_get_stats(uint32_t *irqs, uint32_t *reads, uint32_t *errors);
