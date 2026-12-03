/* Blocks: a falling-block puzzle. Complete a row to clear it; the pace rises every ten rows.
 * Left/Right move, Up rotates, Down drops faster, Space drops at once, P pauses. */
#include <stdio.h>
#include <string.h>

#include "comp/app.h"
#include "comp/keys.h"
#include "comp/sys.h"
#include "comp/term.h"
#include "game.h"

#define WW 10
#define WH 20

void game_quit(void);

/* the seven four-square shapes, each as four (x, y) cells in a 4x4 box, first rotation */
static const int8_t shapes[7][4][2] = {
    {{0, 1}, {1, 1}, {2, 1}, {3, 1}},  /* bar */
    {{1, 0}, {2, 0}, {1, 1}, {2, 1}},  /* square */
    {{1, 0}, {0, 1}, {1, 1}, {2, 1}},  /* tee */
    {{1, 0}, {2, 0}, {0, 1}, {1, 1}},  /* step right */
    {{0, 0}, {1, 0}, {1, 1}, {2, 1}},  /* step left */
    {{0, 0}, {0, 1}, {1, 1}, {2, 1}},  /* hook left */
    {{2, 0}, {0, 1}, {1, 1}, {2, 1}},  /* hook right */
};
static const char glyph[7] = {'#', 'O', 'T', 'S', 'Z', 'J', 'L'};

static uint8_t well[WH][WW];       /* 0 empty, else shape + 1 */
static int8_t cur[4][2];
static int cur_shape, next_shape, px, py;
static int score, lines, level, fall_ticks;
static bool paused;
static int bag[7], bag_n;

static int draw_from_bag(void)
{
    /* every shape once per seven, in random order: fair and less streaky */
    if (!bag_n) {
        for (int i = 0; i < 7; i++)
            bag[i] = i;
        for (int i = 6; i > 0; i--) {
            int j = (int)(game_rand() % (unsigned)(i + 1)), t = bag[i];
            bag[i] = bag[j];
            bag[j] = t;
        }
        bag_n = 7;
    }
    return bag[--bag_n];
}

static bool fits(int8_t c[4][2], int x, int y)
{
    for (int i = 0; i < 4; i++) {
        int cx = x + c[i][0], cy = y + c[i][1];
        if (cx < 0 || cx >= WW || cy >= WH)
            return false;
        if (cy >= 0 && well[cy][cx])
            return false;
    }
    return true;
}

static bool spawn(void)
{
    cur_shape = next_shape;
    next_shape = draw_from_bag();
    memcpy(cur, shapes[cur_shape], sizeof cur);
    px = 3;
    py = -1;
    return fits(cur, px, py);
}

static void blocks_start(void)
{
    memset(well, 0, sizeof well);
    score = lines = 0;
    level = 1;
    fall_ticks = 0;
    paused = false;
    bag_n = 0;
    next_shape = draw_from_bag();
    spawn();
}

static void rotate(void)
{
    if (cur_shape == 1)
        return;                          /* the square looks the same */
    int8_t r[4][2];
    int size = cur_shape == 0 ? 4 : 3;
    for (int i = 0; i < 4; i++) {        /* clockwise in the size x size box */
        r[i][0] = (int8_t)(size - 1 - cur[i][1]);
        r[i][1] = cur[i][0];
    }
    static const int kicks[] = {0, -1, 1, -2, 2};
    for (int k = 0; k < 5; k++)
        if (fits(r, px + kicks[k], py)) {
            memcpy(cur, r, sizeof cur);
            px += kicks[k];
            return;
        }
}

static void lock_piece(void)
{
    for (int i = 0; i < 4; i++) {
        int cy = py + cur[i][1];
        if (cy < 0) {                    /* locked above the top: the well is full */
            char m[96];
            bool best = high_score_submit("blocks", score);
            snprintf(m, sizeof m, "Game over. Score %d, %d rows%s", score, lines, best ? " - a new best!" : "");
            sys_beep(200, 300);
            game_over(m);
            return;
        }
        well[cy][px + cur[i][0]] = (uint8_t)(cur_shape + 1);
    }
    int cleared = 0;
    for (int y = WH - 1; y >= 0; y--) {
        bool full = true;
        for (int x = 0; x < WW; x++)
            full = full && well[y][x];
        if (full) {
            memmove(well[1], well[0], sizeof well[0] * (size_t)y);
            memset(well[0], 0, sizeof well[0]);
            cleared++;
            y++;                         /* look at the same row again */
        }
    }
    static const int pts[] = {0, 100, 300, 500, 800};
    score += pts[cleared] * level;
    lines += cleared;
    level = 1 + lines / 10;
    if (cleared)
        sys_beep(1200 + 200 * cleared, 40);
    if (!spawn()) {
        char m[96];
        bool best = high_score_submit("blocks", score);
        snprintf(m, sizeof m, "Game over. Score %d, %d rows%s", score, lines, best ? " - a new best!" : "");
        sys_beep(200, 300);
        game_over(m);
    }
}

static void step_down(void)
{
    if (fits(cur, px, py + 1))
        py++;
    else
        lock_piece();
}

static void blocks_key(int key)
{
    if (key == KEY_ESC) {
        high_score_submit("blocks", score);
        game_quit();
        return;
    }
    if (key == 'p' || key == 'P') {
        paused = !paused;
        return;
    }
    if (paused)
        return;
    switch (key) {
    case KEY_LEFT: if (fits(cur, px - 1, py)) px--; break;
    case KEY_RIGHT: if (fits(cur, px + 1, py)) px++; break;
    case KEY_UP: rotate(); break;
    case KEY_DOWN: step_down(); score += 1; break;
    case ' ': {
        int n = 0;
        while (fits(cur, px, py + 1)) {
            py++;
            n++;
        }
        score += 2 * n;
        lock_piece();
        break;
    }
    }
}

static void blocks_tick(void)
{
    if (paused)
        return;
    /* ten ticks a second: level 1 falls a row a second, level 9+ every tick */
    int period = 11 - level;
    if (period < 1)
        period = 1;
    if (++fall_ticks >= period) {
        fall_ticks = 0;
        step_down();
    }
}

static void blocks_draw(void)
{
    int top = term_app_top();
    int x0 = (TERM_COLS - WW * 2) / 2 - 8, y0 = top + 1;
    /* the well, two characters per cell so the blocks look square */
    for (int y = 0; y < WH; y++) {
        term_put(x0 - 1, y0 + y, 0xBA, A_DIM);
        term_put(x0 + WW * 2, y0 + y, 0xBA, A_DIM);
        for (int x = 0; x < WW; x++) {
            int v = well[y][x];
            term_puts(x0 + x * 2, y0 + y, v ? A_NORMAL : A_FAINT, v ? "[]" : " .");
        }
    }
    for (int x = -1; x <= WW * 2; x++)
        term_put(x0 + x, y0 + WH, x == -1 ? 0xC8 : x == WW * 2 ? 0xBC : 0xCD, A_DIM);
    /* where the piece would land */
    int gy = py;
    while (fits(cur, px, gy + 1))
        gy++;
    for (int i = 0; i < 4; i++) {
        int gx = px + cur[i][0], yy = gy + cur[i][1];
        if (yy >= 0)
            term_puts(x0 + gx * 2, y0 + yy, A_FAINT, "::");
    }
    for (int i = 0; i < 4; i++) {
        int cx = px + cur[i][0], cy = py + cur[i][1];
        if (cy >= 0)
            term_puts(x0 + cx * 2, y0 + cy, A_BRIGHT, "[]");
    }
    int sx = x0 + WW * 2 + 4;
    term_printf(sx, y0, A_BRIGHT, "Score  %d", score);
    term_printf(sx, y0 + 1, A_NORMAL, "Rows   %d", lines);
    term_printf(sx, y0 + 2, A_NORMAL, "Level  %d", level);
    term_printf(sx, y0 + 3, A_DIM, "Best   %d", high_score("blocks"));
    term_puts(sx, y0 + 5, A_DIM, "Next");
    for (int i = 0; i < 4; i++)
        term_puts(sx + shapes[next_shape][i][0] * 2, y0 + 6 + shapes[next_shape][i][1], A_NORMAL, "[]");
    (void)glyph;
    if (paused)
        term_puts(x0 + WW - 3, y0 + WH / 2, A_INVERSE, " PAUSED ");
    app_footer("Left/Right Move|Up Rotate|Down Faster|Space Drop|P Pause|Esc Quit");
}

const game_t game_blocks = {
    .name = "Blocks", .blurb = "Falling-block puzzle: fill rows to clear them",
    .start = blocks_start, .key = blocks_key, .tick = blocks_tick, .draw = blocks_draw,
};
