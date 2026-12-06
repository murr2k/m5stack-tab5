#include "maze.h"

#include <string.h>

#define MAX_CELLS (MAZE_MAX_COLS * MAZE_MAX_ROWS)

static const int DC[4] = {0, 1, 0, -1}; // N E S W
static const int DR[4] = {-1, 0, 1, 0};
static const uint8_t BIT[4] = {MAZE_N, MAZE_E, MAZE_S, MAZE_W};
static const uint8_t OPP[4] = {MAZE_S, MAZE_W, MAZE_N, MAZE_E};

static uint16_t s_stack[MAX_CELLS]; // DFS stack, then BFS queue
static int16_t s_dist[MAX_CELLS];

void maze_generate(maze_t *m, int cols, int rows, maze_rand_fn rnd)
{
    cols = cols < 2 ? 2 : cols > MAZE_MAX_COLS ? MAZE_MAX_COLS : cols;
    rows = rows < 2 ? 2 : rows > MAZE_MAX_ROWS ? MAZE_MAX_ROWS : rows;
    m->cols = cols;
    m->rows = rows;
    memset(m->walls, MAZE_N | MAZE_E | MAZE_S | MAZE_W, sizeof(m->walls));

    // Randomized DFS. s_dist doubles as the visited mark (-1 = unvisited).
    int n = cols * rows;
    for (int i = 0; i < n; i++) {
        s_dist[i] = -1;
    }
    int start = (int)(rnd() % (uint32_t)n);
    int top = 0;
    s_stack[top++] = (uint16_t)start;
    s_dist[start] = 0;
    while (top > 0) {
        int cur = s_stack[top - 1];
        int c = cur % cols, r = cur / cols;
        int opts[4], k = 0;
        for (int d = 0; d < 4; d++) {
            int nc = c + DC[d], nr = r + DR[d];
            if (nc >= 0 && nc < cols && nr >= 0 && nr < rows && s_dist[nr * cols + nc] < 0) {
                opts[k++] = d;
            }
        }
        if (k == 0) {
            top--; // dead end: backtrack
            continue;
        }
        int d = opts[rnd() % (uint32_t)k];
        int nc = c + DC[d], nr = r + DR[d];
        m->walls[r][c] &= (uint8_t)~BIT[d];
        m->walls[nr][nc] &= (uint8_t)~OPP[d];
        s_dist[nr * cols + nc] = 0;
        s_stack[top++] = (uint16_t)(nr * cols + nc);
    }

    // BFS from the start for the farthest cell.
    for (int i = 0; i < n; i++) {
        s_dist[i] = -1;
    }
    int head = 0, tail = 0, far = start;
    s_stack[tail++] = (uint16_t)start;
    s_dist[start] = 0;
    while (head < tail) {
        int cur = s_stack[head++];
        int c = cur % cols, r = cur / cols;
        if (s_dist[cur] > s_dist[far]) {
            far = cur;
        }
        for (int d = 0; d < 4; d++) {
            if (m->walls[r][c] & BIT[d]) {
                continue;
            }
            int nxt = (r + DR[d]) * cols + (c + DC[d]);
            if (s_dist[nxt] < 0) {
                s_dist[nxt] = (int16_t)(s_dist[cur] + 1);
                s_stack[tail++] = (uint16_t)nxt;
            }
        }
    }
    m->start_c = start % cols;
    m->start_r = start / cols;
    m->goal_c = far % cols;
    m->goal_r = far / cols;
    m->path_len = s_dist[far] + 1;
}
