// Epson RX8130CE real-time clock on the Tab5's internal I2C bus (0x32).
// The clock is kept in UTC.
#pragma once

#include <stdbool.h>
#include <time.h>
#include "driver/i2c_master.h"
#include "esp_err.h"

esp_err_t rx8130_init(i2c_master_bus_handle_t bus);

// *valid is false if the RTC lost its backup supply (VLF flag) or holds an
// out-of-range value, e.g. one written by firmware with a different
// register convention.
esp_err_t rx8130_get_utc(struct tm *utc, bool *valid);

// Writes the time and clears the VLF flag.
esp_err_t rx8130_set_utc(const struct tm *utc);
