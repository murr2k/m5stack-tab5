// BMI270 accelerometer on the internal I2C bus, read by its own task.
// The Espressif bmi270 driver blocks on I2C with no timeout, so it is never
// called from the LVGL task: a hung bus must not freeze the screen.
#pragma once

#include <stdbool.h>
#include "esp_err.h"

// Uploads the BMI270 config (about 8 KB over I2C) and starts the reader task.
// Call after the BSP has initialised the I2C bus.
esp_err_t imu_init(void);

bool imu_ok(void);

// The reader polls at 100 Hz only while active.
void imu_set_active(bool on);

// Latest acceleration in g, sensor axes. False until a sample is in.
bool imu_get_accel(float a[3]);
