// Battery charger (IP2326 via expander 0x44) and INA226 battery monitor (0x41).
#pragma once

#include <stdbool.h>
#include "driver/i2c_master.h"
#include "esp_err.h"

// Enables charging with the factory sequence, starts the INA226 and a 1 s
// sampler task. Logs a battery reading taken before the charger is switched on.
esp_err_t power_init(i2c_master_bus_handle_t bus);

// Battery voltage (V) and pack current (A). Positive = discharging (out of the
// pack), negative = charging. Verified 2026-12-05: unplugging USB gave +78 mA.
esp_err_t power_read(float *volts, float *amps);

// Latest sample from the 1 s sampler, without touching I2C. False until the
// first sample. chg_stat is the level seen by the last power_log().
bool power_get(float *volts, float *amps, char *chg_stat);

// One log line: voltage, current now, min/max since the previous call, and the
// raw CHG_STAT level.
void power_log(void);
