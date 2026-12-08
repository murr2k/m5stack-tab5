// Battery log on the SD card: one CSV row every POWERLOG_PERIOD_S to
// /sdcard/power/YYYY-MM-DD.csv (local date; no-clock.csv until the clock is
// set). Columns: time, uptime_s, volts, milliamps (+ = discharging), chg_stat.
#pragma once

#define POWERLOG_PERIOD_S 10

// Starts the logger task. It writes only while the card is mounted and
// healthy, so it can start before the card is.
void powerlog_start(void);
