/*
 * c6_isp: keep the Tab5's ESP32-C6 powered with no Wi-Fi, so its flash can be
 * read or written over J1 (C6_ISP) with a 3.3 V USB-UART adapter.
 *
 * The P4 reaches the C6's EN through 1k on GPIO15 (schematic p1, R4; 10k
 * pull-up R6 and 1 uF C32 on the C6 side). Commands on the P4's USB console,
 * one per line, each answered with one line starting "c6_isp:":
 *   status   C6 supply and EN state
 *   reset    EN low for 100 ms, then released. With J1 pin 5 (IO9) jumpered
 *            to GND the C6 starts in ROM download mode; without, it boots.
 *   hold     keep EN low (C6 held in reset)
 *   release  release EN (C6 runs)
 *   off, on  switch the C6 supply (WLAN_PWR_EN, expander 0x44 P0)
 *   cycle    supply off for 500 ms, then on
 *
 * Board bring-up is the same BSP calls v0.1.0 makes, minus the display,
 * touch, charger and Wi-Fi; no other expander pin is touched.
 */
#include <ctype.h>
#include <stdio.h>
#include <string.h>

#include "bsp/m5stack_tab5.h"
#include "driver/gpio.h"
#include "driver/usb_serial_jtag.h"
#include "driver/usb_serial_jtag_vfs.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

#define C6_EN_GPIO      GPIO_NUM_15
#define ANTENNA_SEL_PIN IO_EXPANDER_PIN_NUM_0   // expander 0x43 P0: 0 = internal

static bool s_power, s_hold;

static void en_release(void)
{
    gpio_set_direction(C6_EN_GPIO, GPIO_MODE_INPUT);
    gpio_set_pull_mode(C6_EN_GPIO, GPIO_FLOATING);
    s_hold = false;
}

static void en_hold(void)
{
    gpio_set_level(C6_EN_GPIO, 0);
    gpio_set_direction(C6_EN_GPIO, GPIO_MODE_OUTPUT);
    s_hold = true;
}

static esp_err_t supply(bool on)
{
    esp_err_t err = bsp_feature_enable(BSP_FEATURE_WIFI, on);
    if (err == ESP_OK) {
        s_power = on;
    }
    return err;
}

static void report(const char *what, esp_err_t err)
{
    printf("c6_isp: %s %s supply=%s en=%s level=%d\n", what, err == ESP_OK ? "ok" : esp_err_to_name(err),
           s_power ? "on" : "off", s_hold ? "held-low" : "released", gpio_get_level(C6_EN_GPIO));
    fflush(stdout);
}

static void handle(const char *cmd)
{
    esp_err_t err = ESP_OK;
    if (!strcmp(cmd, "status")) {
    } else if (!strcmp(cmd, "reset")) {
        en_hold();
        vTaskDelay(pdMS_TO_TICKS(100));
        en_release();
    } else if (!strcmp(cmd, "hold")) {
        en_hold();
    } else if (!strcmp(cmd, "release")) {
        en_release();
    } else if (!strcmp(cmd, "off")) {
        err = supply(false);
    } else if (!strcmp(cmd, "on")) {
        err = supply(true);
    } else if (!strcmp(cmd, "cycle")) {
        err = supply(false);
        vTaskDelay(pdMS_TO_TICKS(500));
        if (err == ESP_OK) {
            err = supply(true);
        }
    } else {
        printf("c6_isp: unknown '%s' (status reset hold release off on cycle)\n", cmd);
        fflush(stdout);
        return;
    }
    report(cmd, err);
}

void app_main(void)
{
    en_release();   // never drive EN before the C6 supply is known

    ESP_ERROR_CHECK(bsp_i2c_init());
    esp_io_expander_handle_t io43 = bsp_io_expander_init();
    ESP_ERROR_CHECK(io43 ? ESP_OK : ESP_FAIL);
    ESP_ERROR_CHECK(esp_io_expander_set_dir(io43, ANTENNA_SEL_PIN, IO_EXPANDER_OUTPUT));
    ESP_ERROR_CHECK(esp_io_expander_set_level(io43, ANTENNA_SEL_PIN, 0));
    esp_err_t err = supply(true);

    usb_serial_jtag_driver_config_t cfg = USB_SERIAL_JTAG_DRIVER_CONFIG_DEFAULT();
    ESP_ERROR_CHECK(usb_serial_jtag_driver_install(&cfg));
    usb_serial_jtag_vfs_use_driver();
    report("ready", err);

    char line[32];
    size_t n = 0;
    for (;;) {
        uint8_t c;
        if (usb_serial_jtag_read_bytes(&c, 1, portMAX_DELAY) != 1) {
            continue;
        }
        if (c == '\r' || c == '\n') {
            line[n] = '\0';
            if (n) {
                handle(line);
            }
            n = 0;
        } else if (n < sizeof(line) - 1) {
            line[n++] = (char)tolower(c);
        }
    }
}
