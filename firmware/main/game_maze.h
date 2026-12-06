// Tilt maze: a ball rolled by the BMI270 accelerometer through a generated
// maze to a drain. Lives on the second tile of the status screen's tileview.
// LVGL task only.
#pragma once

#include <stdbool.h>
#include "lvgl.h"

void game_maze_create(lv_obj_t *parent);

// Runs physics and the IMU reader only while the maze tile is showing.
void game_maze_set_active(bool on);
