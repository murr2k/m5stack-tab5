// Maze generator: plain C, no LVGL or ESP-IDF, so it can be tested on a host.
#pragma once

#include <stdint.h>

#define MAZE_MAX_COLS 40
#define MAZE_MAX_ROWS 24

enum { MAZE_N = 1, MAZE_E = 2, MAZE_S = 4, MAZE_W = 8 };

typedef struct {
    int cols, rows;
    uint8_t walls[MAZE_MAX_ROWS][MAZE_MAX_COLS]; // MAZE_* bits; a set bit is a wall
    int start_c, start_r;
    int goal_c, goal_r;
    int path_len; // cells on the start-to-goal path, both ends included
} maze_t;

typedef uint32_t (*maze_rand_fn)(void);

// Perfect maze (a spanning tree of the grid: every cell reachable, exactly one
// path between any two) by randomized depth-first search with backtracking.
// The start is a random cell; the goal is the cell farthest from it along the
// maze (breadth-first search), so the path is as long as this maze allows.
// cols/rows are clamped to 2..MAZE_MAX_*. Not reentrant (static work arrays).
void maze_generate(maze_t *m, int cols, int rows, maze_rand_fn rnd);
