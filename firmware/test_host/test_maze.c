// Host test for main/maze.c (no ESP-IDF needed), from firmware/test_host:
//   gcc -std=c11 -O2 -Wall -Wextra -I../main test_maze.c ../main/maze.c -o test_maze && ./test_maze
// Every generated maze must be a perfect maze (spanning tree), walls consistent
// on both sides, the border closed, and the goal the farthest cell from the start.
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "maze.h"

static uint32_t s_x = 12345;
static uint32_t xr(void) { s_x ^= s_x << 13; s_x ^= s_x >> 17; s_x ^= s_x << 5; return s_x; }

static int bfs(const maze_t *m, int sc, int sr, int *dist) {
    int n = m->cols * m->rows, q[MAZE_MAX_COLS * MAZE_MAX_ROWS], h = 0, t = 0, reached = 0;
    for (int i = 0; i < n; i++) dist[i] = -1;
    dist[sr * m->cols + sc] = 0; q[t++] = sr * m->cols + sc;
    static const int dc[4] = {0,1,0,-1}, dr[4] = {-1,0,1,0}, bit[4] = {MAZE_N,MAZE_E,MAZE_S,MAZE_W};
    while (h < t) { int cur = q[h++]; reached++; int c = cur % m->cols, r = cur / m->cols;
        for (int d = 0; d < 4; d++) { if (m->walls[r][c] & bit[d]) continue;
            int nx = (r+dr[d])*m->cols + c+dc[d]; if (dist[nx] < 0) { dist[nx] = dist[cur]+1; q[t++] = nx; } } }
    return reached;
}

int main(void) {
    static const int sizes[][2] = {{15,8},{18,9},{21,11},{25,12},{28,14},{33,16},{2,2},{40,24},{1,1},{99,99}};
    int fails = 0, total = 0; unsigned long long sig_prev = 0; int same = 0;
    for (unsigned s = 0; s < sizeof(sizes)/sizeof(sizes[0]); s++) {
        for (int it = 0; it < 500; it++) {
            maze_t m; maze_generate(&m, sizes[s][0], sizes[s][1], xr); total++;
            int n = m.cols * m.rows, open = 0, bad = 0;
            for (int r = 0; r < m.rows; r++) for (int c = 0; c < m.cols; c++) {
                uint8_t w = m.walls[r][c];
                if (r == 0 && !(w & MAZE_N)) bad = 1;
                if (r == m.rows-1 && !(w & MAZE_S)) bad = 1;
                if (c == 0 && !(w & MAZE_W)) bad = 1;
                if (c == m.cols-1 && !(w & MAZE_E)) bad = 1;
                if (c+1 < m.cols) { int a = !(w & MAZE_E), b = !(m.walls[r][c+1] & MAZE_W); if (a != b) bad = 1; open += a; }
                if (r+1 < m.rows) { int a = !(w & MAZE_S), b = !(m.walls[r+1][c] & MAZE_N); if (a != b) bad = 1; open += a; }
            }
            int dist[MAZE_MAX_COLS * MAZE_MAX_ROWS];
            int reached = bfs(&m, m.start_c, m.start_r, dist);
            int maxd = 0; for (int i = 0; i < n; i++) if (dist[i] > maxd) maxd = dist[i];
            int gd = dist[m.goal_r * m.cols + m.goal_c];
            if (reached != n) bad = 1;          // connected
            if (open != n - 1) bad = 1;         // tree: exactly n-1 passages
            if (gd != maxd || m.path_len != gd + 1) bad = 1;
            unsigned long long sig = 1469598103934665603ULL;
            for (int r = 0; r < m.rows; r++) for (int c = 0; c < m.cols; c++) sig = (sig ^ m.walls[r][c]) * 1099511628211ULL;
            if (sig == sig_prev) same++;
            sig_prev = sig;
            if (bad) { fails++; if (fails < 5) printf("FAIL size %dx%d iter %d\n", m.cols, m.rows, it); }
            if (it == 0) printf("%2dx%-2d start (%d,%d) goal (%d,%d) path %d of %d cells\n", m.cols, m.rows, m.start_c, m.start_r, m.goal_c, m.goal_r, m.path_len, n);
        }
    }
    printf("%d mazes, %d failures, %d identical back-to-back\n", total, fails, same);
    // Print one small maze.
    maze_t m; maze_generate(&m, 12, 6, xr);
    for (int c = 0; c < m.cols; c++) {
        printf("+--");
    }
    printf("+\n");
    for (int r = 0; r < m.rows; r++) {
        printf("|");
        for (int c = 0; c < m.cols; c++) {
            const char *mid = (c == m.start_c && r == m.start_r) ? "()" : (c == m.goal_c && r == m.goal_r) ? "[]" : "  ";
            printf("%s%s", mid, (m.walls[r][c] & MAZE_E) ? "|" : " ");
        }
        printf("\n+");
        for (int c = 0; c < m.cols; c++) {
            printf("%s+", (m.walls[r][c] & MAZE_S) ? "--" : "  ");
        }
        printf("\n");
    }
    return fails != 0;
}
