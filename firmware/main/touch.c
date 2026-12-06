#include "touch.h"

#include <stdbool.h>
#include "bsp/m5stack_tab5.h"
#include "driver/gpio.h"
#include "driver/i2c_master.h"
#include "esp_attr.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

static const char *TAG = "touch";

// Sitronix "ST7123 TDDI Interface Protocol" V01.11: 16-bit register
// addresses, big endian. 0x0009 holds the number of report slots; 0x0010 is
// the status byte (bit 3: coordinates present), then gesture and key bytes,
// then 7-byte reports from 0x0014 {valid | X_H[5:0], X_L, Y_H[5:0], Y_L, area,
// intensity, reserved}. INT (active low) is asserted once per report while
// touched and held until the host has read through the last slot, so every
// read covers all slots: one transaction from 0x0010. The BSP driver makes
// three reads per poll at 100 kHz (8 ms measured).
#define TP_ADDR 0x55
#define TP_SCL_HZ 300000 // spec maximum 400 kHz with tLOW, tHIGH >= 1.25 us; keep margin
#define REG_FW_VERSION 0x0000
#define REG_MAX_TOUCHES 0x0009
#define REG_STATUS 0x0010
#define STATUS_COORD 0x08
#define REPORT_LEN 7
#define REPORT_OFS 4 // 0x0014 - 0x0010
#define MAX_SLOTS 10
#define REPORT_VALID 0x80
#define POLL_MS 10        // fallback poll while a finger is down
#define INT_LOW_MS 4      // INT still low after a read: read again this soon
#define I2C_TIMEOUT_MS 50 // a hung bus fails the read; this is not the LVGL task

static i2c_master_dev_handle_t s_dev;
static TaskHandle_t s_task;
static portMUX_TYPE s_mux = portMUX_INITIALIZER_UNLOCKED;
static int s_read_len = REPORT_OFS + REPORT_LEN * MAX_SLOTS;
static bool s_pressed;
static uint16_t s_x, s_y;
static volatile uint32_t s_irqs;
static uint32_t s_reads, s_errors;

static void IRAM_ATTR on_int(void *arg)
{
    (void)arg;
    s_irqs++;
    BaseType_t woken = pdFALSE;
    vTaskNotifyGiveFromISR(s_task, &woken);
    portYIELD_FROM_ISR(woken);
}

static esp_err_t read_regs(uint16_t reg, uint8_t *buf, size_t len)
{
    const uint8_t addr[2] = {reg >> 8, reg & 0xFF};
    return i2c_master_transmit_receive(s_dev, addr, sizeof(addr), buf, len, I2C_TIMEOUT_MS);
}

// One I2C transaction through the last slot (this also releases INT).
// Returns the pressed state; on a bus error keeps the previous state so a
// drag survives one failed read.
static bool read_point(bool was_pressed)
{
    uint8_t b[REPORT_OFS + REPORT_LEN * MAX_SLOTS];
    s_reads++;
    if (read_regs(REG_STATUS, b, s_read_len) != ESP_OK) {
        s_errors++;
        return was_pressed;
    }
    bool pressed = false;
    uint16_t x = 0, y = 0;
    if (b[0] & STATUS_COORD) {
        for (int i = REPORT_OFS; i + REPORT_LEN <= s_read_len; i += REPORT_LEN) {
            const uint8_t *r = &b[i];
            if (r[0] & REPORT_VALID) { // first valid slot drives the pointer
                x = (uint16_t)((r[0] & 0x3F) << 8 | r[1]);
                y = (uint16_t)((r[2] & 0x3F) << 8 | r[3]);
                pressed = true;
                break;
            }
        }
    }
    portENTER_CRITICAL(&s_mux);
    s_pressed = pressed;
    if (pressed) { // on release LVGL keeps the last position
        s_x = x;
        s_y = y;
    }
    portEXIT_CRITICAL(&s_mux);
    return pressed;
}

static void touch_task(void *arg)
{
    (void)arg;
    bool pressed = false;
    for (;;) {
        // Idle with INT high: sleep until the next falling edge. INT still low
        // after a read means a report is pending (or was not released): read
        // again soon, as no new edge will come. Touched: read on each edge,
        // with a fallback poll in case the controller signals only press and
        // release (seen on this ST7121 with the BSP driver).
        TickType_t wait = portMAX_DELAY;
        if (gpio_get_level(BSP_LCD_TOUCH_INT) == 0) {
            wait = pdMS_TO_TICKS(INT_LOW_MS);
        } else if (pressed) {
            wait = pdMS_TO_TICKS(POLL_MS);
        }
        ulTaskNotifyTake(pdTRUE, wait);
        pressed = read_point(pressed);
    }
}

static void lv_read(lv_indev_t *indev, lv_indev_data_t *data)
{
    (void)indev;
    portENTER_CRITICAL(&s_mux);
    data->point.x = s_x;
    data->point.y = s_y;
    data->state = s_pressed ? LV_INDEV_STATE_PRESSED : LV_INDEV_STATE_RELEASED;
    portEXIT_CRITICAL(&s_mux);
}

// ST7123/ST7121 panels answer at 0x55; the older GT911 panel does not.
static esp_err_t dev_init(void)
{
    if (s_dev) {
        return ESP_OK;
    }
    if (i2c_master_probe(bsp_i2c_get_handle(), TP_ADDR, I2C_TIMEOUT_MS) != ESP_OK) {
        return ESP_ERR_NOT_FOUND;
    }
    const i2c_device_config_t cfg = {
        .dev_addr_length = I2C_ADDR_BIT_LEN_7,
        .device_address = TP_ADDR,
        .scl_speed_hz = TP_SCL_HZ,
    };
    return i2c_master_bus_add_device(bsp_i2c_get_handle(), &cfg, &s_dev);
}

int touch_fw_version(void)
{
    uint8_t v = 0;
    if (dev_init() != ESP_OK || read_regs(REG_FW_VERSION, &v, 1) != ESP_OK) {
        return -1;
    }
    return v;
}

lv_indev_t *touch_start(lv_display_t *disp)
{
    if (dev_init() != ESP_OK) {
        ESP_LOGW(TAG, "no ST712x at 0x%02x: keeping the BSP touch driver", TP_ADDR);
        return NULL;
    }
    uint8_t slots = 0;
    if (read_regs(REG_MAX_TOUCHES, &slots, 1) == ESP_OK && slots >= 1 && slots <= MAX_SLOTS) {
        s_read_len = REPORT_OFS + REPORT_LEN * slots;
    }
    ESP_LOGI(TAG, "%u report slots, %d-byte reads at %d kHz", slots, s_read_len, TP_SCL_HZ / 1000);
    if (xTaskCreate(touch_task, "touch", 3072, NULL, 5, &s_task) != pdPASS) {
        ESP_LOGE(TAG, "task create failed");
        return NULL;
    }

    esp_err_t err = gpio_install_isr_service(0);
    if (err != ESP_OK && err != ESP_ERR_INVALID_STATE) {
        ESP_LOGE(TAG, "GPIO ISR service: %s", esp_err_to_name(err));
    }
    gpio_set_intr_type(BSP_LCD_TOUCH_INT, GPIO_INTR_NEGEDGE);
    gpio_isr_handler_add(BSP_LCD_TOUCH_INT, on_int, NULL);
    gpio_intr_enable(BSP_LCD_TOUCH_INT);
    xTaskNotifyGive(s_task); // one read now, in case a finger is already down

    lv_indev_t *in = lv_indev_create();
    lv_indev_set_type(in, LV_INDEV_TYPE_POINTER);
    lv_indev_set_read_cb(in, lv_read);
    lv_indev_set_display(in, disp);
    // LVGL polls a RAM copy, which costs microseconds; the I2C reads happen
    // only while a finger is down.
    lv_timer_set_period(lv_indev_get_read_timer(in), POLL_MS);
    ESP_LOGI(TAG, "interrupt-driven touch on GPIO %d", BSP_LCD_TOUCH_INT);
    return in;
}

void touch_get_stats(uint32_t *irqs, uint32_t *reads, uint32_t *errors)
{
    *irqs = s_irqs;
    *reads = s_reads;
    *errors = s_errors;
}
