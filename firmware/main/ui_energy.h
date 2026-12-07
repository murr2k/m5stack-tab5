// Power tile: the house's live draw, 24 h use and bill so far from the
// linknode.com Eagle-200 monitor. Data comes from energy.c. LVGL task only.
#pragma once

#include <stdbool.h>
#include "lvgl.h"

// big: the large-number font (the status clock's TinyTTF font).
void ui_energy_create(lv_obj_t *tile, const lv_font_t *big);

// Fetches only while the tile shows.
void ui_energy_set_active(bool on);

// Once a second, from the status screen's timer.
void ui_energy_tick(void);
