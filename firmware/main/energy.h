// Home power feed: the Eagle-200 monitor behind linknode.com, polled over
// plain HTTP while the power tile shows (energy.c). No LVGL in here.
#pragma once

#include <stdbool.h>
#include <stdint.h>
#include <time.h>

#define ENERGY_PTS 360      // 24 h chart, 4 min a point
#define ENERGY_GAP INT32_MAX // no reading in that slot (LV_CHART_POINT_NONE)

typedef struct {
    // GET /api/stats
    bool have_stats;
    float power_w;            // latest meter reading
    time_t reading_time;      // UTC time of that reading, 0 if unknown
    float avg_24h_w, min_24h_w, max_24h_w;
    float cost_24h, rate_kwh; // 24 h energy at the Tier 1 rate, that rate
    int reads_rx, reads_exp;  // meter readings received / expected in 24 h
    float bp_kwh, bp_cost, bp_projected; // billing period so far, projected bill
    int bp_day, bp_days;      // days elapsed, period length
    int32_t bp_first, bp_last; // first and last day of the period, days since 1970
    // GET /api/dashboard?range=24h
    bool have_series;
    uint32_t series_seq;      // changes when the arrays below change
    int32_t mean_w[ENERGY_PTS], max_w[ENERGY_PTS];
    // Last fetch problem, "" once a fetch succeeds.
    char err[48];
} energy_data_t;

// Polls only while on; turning it on fetches at once. Starts the fetch task
// on first use. LVGL task only (single caller).
void energy_set_active(bool on);

// Copies the data into *out when it changed since *seq; returns false and
// leaves *out alone otherwise.
bool energy_get(energy_data_t *out, uint32_t *seq);
