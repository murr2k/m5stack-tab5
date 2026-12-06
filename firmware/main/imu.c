#include "imu.h"

#include "bmi270.h"
#include "bsp/m5stack_tab5.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

static const char *TAG = "imu";

#define PERIOD_MS 10

static bmi270_handle_t *s_dev;
static TaskHandle_t s_task;
static volatile bool s_active;
static portMUX_TYPE s_mux = portMUX_INITIALIZER_UNLOCKED;
static float s_acc[3];
static bool s_have;

static void reader_task(void *arg)
{
    (void)arg;
    TickType_t last = xTaskGetTickCount();
    int errors = 0;
    for (;;) {
        if (!s_active) {
            ulTaskNotifyTake(pdTRUE, portMAX_DELAY);
            last = xTaskGetTickCount();
            continue;
        }
        float x, y, z;
        if (bmi270_get_acce_data(s_dev, &x, &y, &z) == ESP_OK) {
            portENTER_CRITICAL(&s_mux);
            s_acc[0] = x;
            s_acc[1] = y;
            s_acc[2] = z;
            s_have = true;
            portEXIT_CRITICAL(&s_mux);
        } else if (++errors % 100 == 1) {
            ESP_LOGW(TAG, "read failed (%d so far)", errors);
        }
        vTaskDelayUntil(&last, pdMS_TO_TICKS(PERIOD_MS));
    }
}

esp_err_t imu_init(void)
{
    i2c_master_bus_handle_t bus = bsp_i2c_get_handle();
    if (!bus) {
        return ESP_ERR_INVALID_STATE;
    }
    bmi270_driver_config_t drv = {
        .addr = BMI270_I2C_ADDRESS_L,
        .interface = BMI270_USE_I2C,
        .i2c_bus = bus,
    };
    esp_err_t err = bmi270_create(&drv, &s_dev);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "BMI270 not found or config upload failed: %s", esp_err_to_name(err));
        s_dev = NULL;
        return err;
    }
    bmi270_config_t cfg = {
        .acce_odr = BMI270_ACC_ODR_100_HZ,
        .acce_range = BMI270_ACC_RANGE_2_G,
        .gyro_odr = BMI270_GYR_ODR_25_HZ, // unused; lowest rate
        .gyro_range = BMI270_GYR_RANGE_2000_DPS,
    };
    err = bmi270_start(s_dev, &cfg);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "BMI270 start failed: %s", esp_err_to_name(err));
        bmi270_delete(s_dev);
        s_dev = NULL;
        return err;
    }
    if (xTaskCreate(reader_task, "imu", 3072, NULL, 4, &s_task) != pdPASS) {
        return ESP_ERR_NO_MEM;
    }
    float x = 0, y = 0, z = 0;
    vTaskDelay(pdMS_TO_TICKS(20));
    bmi270_get_acce_data(s_dev, &x, &y, &z);
    ESP_LOGI(TAG, "BMI270 ready, accel %.2f %.2f %.2f g", x, y, z);
    return ESP_OK;
}

bool imu_ok(void)
{
    return s_task != NULL;
}

void imu_set_active(bool on)
{
    s_active = on;
    if (on && s_task) {
        xTaskNotifyGive(s_task);
    }
}

bool imu_get_accel(float a[3])
{
    portENTER_CRITICAL(&s_mux);
    bool have = s_have;
    a[0] = s_acc[0];
    a[1] = s_acc[1];
    a[2] = s_acc[2];
    portEXIT_CRITICAL(&s_mux);
    return have;
}
