/* Snake: eat, grow, don't bite yourself or the wall. It speeds up as it grows. */
#include <stdio.h>

#include "comp/app.h"
#include "comp/keys.h"
#include "comp/sys.h"
#include "comp/term.h"
#include "game.h"

#define W 78
#define H 25
#define MAXLEN (W * H)

void game_quit(void);

static struct seg {
    uint8_t x, y;
} *body;                           /* [MAXLEN], in game_mem() */
_Static_assert(sizeof(struct seg) * MAXLEN <= GAME_MEM, "snake state");
static int head, len;              /* ring buffer: body[head] is the head */
static int dx, dy, ndx, ndy;
static int fx, fy;
static int score, ticks;
static bool paused;
static int field_h;

static bool on_snake(int x, int y, bool skip_tail)
{
    for (int i = 0; i < len - (skip_tail ? 1 : 0); i++) {
        int k = (head - i + MAXLEN) % MAXLEN;
        if (body[k].x == x && body[k].y == y)
            return true;
    }
    return false;
}

static void place_food(void)
{
    do {
        fx = 1 + (int)(game_rand() % (W - 2));
        fy = 1 + (int)(game_rand() % (unsigned)(field_h - 2));
    } while (on_snake(fx, fy, false));
}

static void snake_start(void)
{
    body = game_mem(sizeof *body * MAXLEN);
    field_h = term_app_rows() - 1 < H ? term_app_rows() - 1 : H;
    len = 4;
    head = len - 1;
    for (int i = 0; i < len; i++) {
        body[i].x = (uint8_t)(10 + i);
        body[i].y = (uint8_t)(field_h / 2);
    }
    dx = ndx = 1;
    dy = ndy = 0;
    score = 0;
    ticks = 0;
    paused = false;
    place_food();
}

static void snake_key(int key)
{
    switch (key) {
    case KEY_UP: if (dy == 0) { ndx = 0; ndy = -1; } break;
    case KEY_DOWN: if (dy == 0) { ndx = 0; ndy = 1; } break;
    case KEY_LEFT: if (dx == 0) { ndx = -1; ndy = 0; } break;
    case KEY_RIGHT: if (dx == 0) { ndx = 1; ndy = 0; } break;
    case ' ': case 'p': case 'P': paused = !paused; break;
    case KEY_ESC: game_quit(); break;
    }
}

static void snake_tick(void)
{
    if (paused)
        return;
    /* starts at 5 moves a second, up to 10 */
    int period = len < 10 ? 2 : 1;
    if (++ticks < period)
        return;
    ticks = 0;
    dx = ndx;
    dy = ndy;
    int nx = body[head].x + dx, ny = body[head].y + dy;
    bool eat = nx == fx && ny == fy;
    if (nx <= 0 || nx >= W - 1 || ny <= 0 || ny >= field_h - 1 || on_snake(nx, ny, !eat)) {
        sys_beep(200, 300);
        char m[96];
        bool best = high_score_submit("snake", score);
        snprintf(m, sizeof m, "Game over. Score %d%s", score, best ? " - a new best!" : "");
        game_over(m);
        return;
    }
    head = (head + 1) % MAXLEN;
    body[head].x = (uint8_t)nx;
    body[head].y = (uint8_t)ny;
    if (eat) {
        len++;
        score += 10;
        sys_beep(1800, 20);
        if (len >= MAXLEN - 10) {
            game_over("You filled the screen!");
            return;
        }
        place_food();
    }
}

static void snake_draw(void)
{
    int top = term_app_top(), x0 = (TERM_COLS - W) / 2;
    term_printf(x0, top, A_BRIGHT, "Score %d", score);
    term_printf(x0 + W - 20, top, A_DIM, "%20s", paused ? "PAUSED (Space)" : "");
    int y0 = top + 1;
    term_box(x0, y0, W, field_h, A_DIM, NULL);
    term_put(x0 + fx, y0 + fy, '*', A_BRIGHT);
    for (int i = 0; i < len; i++) {
        int k = (head - i + MAXLEN) % MAXLEN;
        term_put(x0 + body[k].x, y0 + body[k].y, i == 0 ? '@' : 'o', i == 0 ? A_BRIGHT : A_NORMAL);
    }
    app_footer("Arrows Steer|Space Pause|Esc Quit");
}

const game_t game_snake = {
    .name = "Snake", .blurb = "Eat and grow; arrows steer, Space pauses",
    .start = snake_start, .key = snake_key, .tick = snake_tick, .draw = snake_draw,
};
