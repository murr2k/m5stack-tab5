// Scripted display benchmark (CONFIG_APP_BENCH): runs the same sequence of
// full-screen redraws, small updates and tile swipes on every build and logs
// one "BENCH" line per scenario, so display back ends can be compared without
// hand swiping. Uses only LVGL calls, so it runs unchanged on any back end.
#pragma once

#include <stdbool.h>
#include "lvgl.h"

// Takes (true) or releases (false) the LVGL lock of the back end in use.
typedef void (*bench_lock_fn)(bool take);

// Starts the benchmark task; it waits CONFIG_APP_BENCH_DELAY_S seconds, then
// runs once. tv is the tileview whose first two tiles are swiped between.
void bench_start(lv_display_t *disp, lv_obj_t *tv, bench_lock_fn lock);
