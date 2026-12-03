/* Games: the game list, high scores, and the app that hosts whichever game is running. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "comp/app.h"
#include "comp/mem.h"
#include "comp/keys.h"
#include "comp/sys.h"
#include "comp/term.h"
#include "comp/ui.h"
#include "comp/util.h"
#include "game.h"

static const game_t *const games[] = {&game_snake, &game_blocks, &game_adventure, &game_dungeon};
#define NGAMES ((int)(sizeof games / sizeof games[0]))

static const game_t *playing;
static void *block;                  /* game_mem(), in the app arena while Games is in front */
static ui_list_t list = {.count = NGAMES};
static uint32_t rng_state;

unsigned game_rand(void)
{
    if (!rng_state)
        rng_state = (uint32_t)sys_time() ^ sys_ms() ^ 0x9e3779b9u;
    /* xorshift32 */
    rng_state ^= rng_state << 13;
    rng_state ^= rng_state >> 17;
    rng_state ^= rng_state << 5;
    return rng_state;
}

int high_score(const char *game)
{
    char k[32];
    snprintf(k, sizeof k, "hs_%s", game);
    return cfg_get_int(k, 0);
}

bool high_score_submit(const char *game, int score)
{
    char k[32];
    snprintf(k, sizeof k, "hs_%s", game);
    if (score <= cfg_get_int(k, 0))
        return false;
    cfg_set_int(k, score);
    cfg_save();
    return true;
}

static void over_cb(void *ctx)
{
    (void)ctx;
}

void game_over(const char *msg)
{
    playing = NULL;
    term_cursor(-1, -1);
    ui_message(msg);
    (void)over_cb;
    app_redraw();
}

static void item(int i, char *out, int n, uint8_t *attr, void *ctx)
{
    (void)attr;
    (void)ctx;
    char best[24] = "";
    char id[16];
    str_copy(id, games[i]->name, sizeof id);
    for (char *s = id; *s; s++)
        *s = (char)(*s >= 'A' && *s <= 'Z' ? *s + 32 : *s);
    int hs = high_score(id);
    if (hs)
        snprintf(best, sizeof best, "best %d", hs);
    snprintf(out, (size_t)n, "  %-12s %-50s %s", games[i]->name, games[i]->blurb, best);
}

static void games_draw(void)
{
    if (playing) {
        playing->draw();
        return;
    }
    int top = term_app_top();
    ui_center(top + 1, A_BRIGHT, "G A M E S");
    list_draw(&list, 2, top + 3, TERM_COLS - 4, NGAMES, item, NULL);
    app_footer("Enter Play|Esc Back");
}

static void games_key(int key)
{
    if (playing) {
        playing->key(key);
        app_redraw();
        return;
    }
    if (list_key(&list, key)) {
        app_redraw();
        return;
    }
    if (key == KEY_ESC)
        app_back();
    else if (key == KEY_ENTER && list.sel >= 0) {
        playing = games[list.sel];
        playing->start();
        app_redraw();
    }
}

static void games_tick(void)
{
    if (playing && playing->tick && !ui_dialog_active()) {
        playing->tick();
        app_redraw();
    }
}

void *game_mem(size_t n)
{
    if (n > GAME_MEM || !block) {        /* a programming error: the asserts in each game catch it */
        sys_log("game_mem: %u bytes", (unsigned)n);
        sys_reboot(false);
        abort();
    }
    memset(block, 0, GAME_MEM);
    return block;
}

static void games_enter(const char *arg)
{
    if (!block)
        block = app_mem(GAME_MEM);
    if (arg && *arg)
        for (int i = 0; i < NGAMES; i++)
            if (str_iequal(games[i]->name, arg)) {
                list.sel = i;
                playing = games[i];
                playing->start();
            }
}

static void games_leave(void)
{
    /* games that can be resumed save; the rest simply end */
    if (playing && playing->save)
        playing->save();
    playing = NULL;
    block = NULL;                    /* the arena is emptied next */
    term_cursor(-1, -1);
}

/* a game that wants to stop itself (Esc) without a message */
void game_quit(void)
{
    playing = NULL;
    term_cursor(-1, -1);
    app_redraw();
}

const app_t app_games = {
    .id = "games", .title = "Games", .blurb = "Snake, Blocks, an adventure and a dungeon",
    .enter = games_enter, .leave = games_leave, .key = games_key, .tick = games_tick, .draw = games_draw,
    .save = games_leave,
};
