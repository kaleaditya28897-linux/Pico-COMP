/* Dungeon: "Deep Halls", a small original roguelike.
 * Go down eight levels, take the Amulet of Dawn from the bottom and climb back out. Arrow keys move
 * (bump to fight), > and < use stairs, g picks up, q drinks a potion, Esc leaves (the game is saved).
 * Monsters get tougher as you go down; weapons and armour you find replace yours if they are better. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "comp/app.h"
#include "comp/keys.h"
#include "comp/sys.h"
#include "comp/term.h"
#include "comp/util.h"
#include "comp/vfs.h"
#include "game.h"

void game_quit(void);

#define MW 78
#define MH 21
#define NMON 24
#define NITEM 24
#define LAST_DEPTH 8
#define SAVE_FILE HOME "/games/dungeon.sav"

enum { T_ROCK, T_FLOOR, T_DOWN, T_UP, T_DOOR };

typedef struct {
    uint8_t x, y, kind;
    int8_t hp;
    bool awake;
} mon_t;

typedef struct {
    uint8_t x, y, kind, power;   /* kind: 0 none, 1 gold, 2 potion, 3 weapon, 4 armour, 5 amulet */
} thing_t;

static const struct {
    char ch;
    const char *name;
    int8_t hp, att, def, xp;
    uint8_t depth;              /* first appears from this depth */
} kinds[] = {
    {'r', "rat", 3, 1, 0, 1, 1},      {'k', "kobold", 5, 2, 0, 2, 1},    {'j', "jackal", 4, 2, 1, 2, 2},
    {'g', "goblin", 8, 3, 1, 4, 2},   {'s', "skeleton", 10, 4, 2, 6, 3}, {'o', "orc", 14, 5, 2, 8, 4},
    {'w', "wraith", 16, 6, 3, 12, 5}, {'T', "troll", 26, 7, 3, 18, 6},   {'D', "drake", 34, 9, 4, 30, 7},
};
#define NKINDS ((int)(sizeof kinds / sizeof kinds[0]))

typedef struct {
    uint8_t map[MH][MW];
    uint8_t seen[MH][MW];
    mon_t mon[NMON];
    thing_t thing[NITEM];
    uint8_t px, py, depth, deepest;
    int16_t hp, maxhp, att, def, xp, level, gold, potions, turns;
    bool amulet, over;
    char msg[2][80];
} dstate_t;

static dstate_t *gs;                /* in game_mem() */
_Static_assert(sizeof(dstate_t) <= GAME_MEM, "dungeon state");
static bool active;

static void msg(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
#include <stdarg.h>
static void msg(const char *fmt, ...)
{
    memcpy(gs->msg[0], gs->msg[1], sizeof gs->msg[0]);
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(gs->msg[1], sizeof gs->msg[1], fmt, ap);
    va_end(ap);
}

static int rnd(int n) { return n > 0 ? (int)(game_rand() % (unsigned)n) : 0; }

/* ---------- level generation ---------- */

typedef struct {
    int x, y, w, h;
} rect_t;

static void carve(rect_t r)
{
    for (int y = r.y; y < r.y + r.h; y++)
        for (int x = r.x; x < r.x + r.w; x++)
            gs->map[y][x] = T_FLOOR;
}

static void tunnel(int x1, int y1, int x2, int y2)
{
    int x = x1, y = y1;
    bool horiz_first = rnd(2);
    while (x != x2 || y != y2) {
        if ((horiz_first && x != x2) || y == y2)
            x += x2 > x ? 1 : -1;
        else
            y += y2 > y ? 1 : -1;
        if (gs->map[y][x] == T_ROCK)
            gs->map[y][x] = T_FLOOR;
    }
}

static bool free_spot(int x, int y)
{
    if (gs->map[y][x] != T_FLOOR || (x == gs->px && y == gs->py))
        return false;
    for (int i = 0; i < NMON; i++)
        if (gs->mon[i].hp > 0 && gs->mon[i].x == x && gs->mon[i].y == y)
            return false;
    for (int i = 0; i < NITEM; i++)
        if (gs->thing[i].kind && gs->thing[i].x == x && gs->thing[i].y == y)
            return false;
    return true;
}

static void random_spot(rect_t *rooms, int nrooms, int *x, int *y)
{
    for (int tries = 0; tries < 500; tries++) {
        rect_t r = rooms[rnd(nrooms)];
        *x = r.x + rnd(r.w);
        *y = r.y + rnd(r.h);
        if (free_spot(*x, *y))
            return;
    }
}

static void new_level(bool going_down)
{
    memset(gs->map, T_ROCK, sizeof gs->map);
    memset(gs->seen, 0, sizeof gs->seen);
    memset(gs->mon, 0, sizeof gs->mon);
    memset(gs->thing, 0, sizeof gs->thing);
    rect_t rooms[9];
    int n = 0;
    /* a 3 x 3 grid of cells, one room in most of them, joined in order */
    for (int cy = 0; cy < 3; cy++)
        for (int cx = 0; cx < 3; cx++) {
            if (n >= 2 && rnd(5) == 0)
                continue;
            int cw = MW / 3, ch = MH / 3;
            rect_t r;
            r.w = 4 + rnd(cw - 7);
            r.h = 2 + rnd(ch - 3);
            r.x = cx * cw + 1 + rnd(cw - r.w - 2);
            r.y = cy * ch + 1 + rnd(ch - r.h - 1);
            if (r.y + r.h >= MH - 1)
                r.h = MH - 2 - r.y;
            carve(r);
            rooms[n++] = r;
        }
    for (int i = 1; i < n; i++)
        tunnel(rooms[i - 1].x + rooms[i - 1].w / 2, rooms[i - 1].y + rooms[i - 1].h / 2, rooms[i].x + rooms[i].w / 2,
               rooms[i].y + rooms[i].h / 2);
    if (n > 3)                                   /* one loop so it is not a single line */
        tunnel(rooms[0].x + 1, rooms[0].y + 1, rooms[n - 1].x + 1, rooms[n - 1].y + 1);
    /* stairs: arrive on the matching staircase */
    int a = rnd(n), b = (a + 1 + rnd(n - 1)) % n;
    int ux = rooms[a].x + rnd(rooms[a].w), uy = rooms[a].y + rnd(rooms[a].h);
    int dx = rooms[b].x + rnd(rooms[b].w), dy = rooms[b].y + rnd(rooms[b].h);
    gs->map[uy][ux] = T_UP;
    if (gs->depth < LAST_DEPTH)
        gs->map[dy][dx] = T_DOWN;
    gs->px = (uint8_t)(going_down ? ux : dx);
    gs->py = (uint8_t)(going_down ? uy : dy);
    if (!going_down && gs->depth == LAST_DEPTH) {
        gs->px = (uint8_t)ux;
        gs->py = (uint8_t)uy;
    }
    /* monsters */
    int nm = 3 + gs->depth + rnd(3);
    for (int i = 0; i < nm && i < NMON; i++) {
        int k;
        do
            k = rnd(NKINDS);
        while (kinds[k].depth > gs->depth || kinds[k].depth + 4 < gs->depth);
        int x, y;
        random_spot(rooms, n, &x, &y);
        if (abs(x - gs->px) + abs(y - gs->py) < 6)
            continue;                            /* not right next to the stairs you came down */
        gs->mon[i] = (mon_t){(uint8_t)x, (uint8_t)y, (uint8_t)k, kinds[k].hp, false};
    }
    /* things */
    int nt = 4 + rnd(4);
    for (int i = 0; i < nt && i < NITEM - 1; i++) {
        int x, y, r = rnd(10);
        random_spot(rooms, n, &x, &y);
        thing_t t = {(uint8_t)x, (uint8_t)y, 1, (uint8_t)(5 + rnd(10 * gs->depth))};
        if (r >= 5 && r < 8)
            t.kind = 2;
        else if (r == 8)
            t = (thing_t){(uint8_t)x, (uint8_t)y, 3, (uint8_t)(1 + gs->depth / 2 + rnd(3))};
        else if (r == 9)
            t = (thing_t){(uint8_t)x, (uint8_t)y, 4, (uint8_t)(gs->depth / 2 + rnd(3))};
        gs->thing[i] = t;
    }
    if (gs->depth == LAST_DEPTH && !gs->amulet) {
        int x, y;
        random_spot(rooms, n, &x, &y);
        gs->thing[NITEM - 1] = (thing_t){(uint8_t)x, (uint8_t)y, 5, 0};
    }
}

/* ---------- sight ---------- */

static bool clear_line(int x0, int y0, int x1, int y1)
{
    int dx = abs(x1 - x0), sx = x0 < x1 ? 1 : -1, dy = -abs(y1 - y0), sy = y0 < y1 ? 1 : -1, err = dx + dy;
    for (;;) {
        if (x0 == x1 && y0 == y1)
            return true;
        if ((x0 != gs->px || y0 != gs->py) && gs->map[y0][x0] == T_ROCK)
            return false;
        int e2 = 2 * err;
        if (e2 >= dy) {
            err += dy;
            x0 += sx;
        }
        if (e2 <= dx) {
            err += dx;
            y0 += sy;
        }
    }
}

static bool visible(int x, int y)
{
    int dx = x - gs->px, dy = y - gs->py;
    if (dx * dx + dy * dy * 4 > 81)              /* torchlight radius, rows are tall */
        return false;
    return clear_line(gs->px, gs->py, x, y);
}

static void update_seen(void)
{
    for (int y = 0; y < MH; y++)
        for (int x = 0; x < MW; x++)
            if (!gs->seen[y][x] && visible(x, y))
                gs->seen[y][x] = 1;
}

/* ---------- turns ---------- */

static void end_game(bool won)
{
    int score = gs->gold + gs->deepest * 100 + gs->xp + (won ? 2000 : 0);
    gs->over = true;
    bool best = high_score_submit("dungeon", score);
    vfs_remove(SAVE_FILE);
    char m[160];
    if (won)
        snprintf(m, sizeof m, "You climb into the dawn with the Amulet! Score %d%s", score, best ? " - a new best!" : "");
    else
        snprintf(m, sizeof m, "You died on level %d. Score %d%s", gs->depth, score, best ? " - a new best!" : "");
    active = false;
    game_over(m);
}

static void hit_player(mon_t *m)
{
    int dmg = kinds[m->kind].att + rnd(3) - 1 - gs->def;
    if (rnd(10) < 2)
        dmg = 0;
    if (dmg <= 0) {
        msg("The %s misses.", kinds[m->kind].name);
        return;
    }
    gs->hp = (int16_t)(gs->hp - dmg);
    msg("The %s hits you for %d.", kinds[m->kind].name, dmg);
    if (gs->hp <= 0)
        end_game(false);
}

static void monsters_act(void)
{
    for (int i = 0; i < NMON && !gs->over; i++) {
        mon_t *m = &gs->mon[i];
        if (m->hp <= 0)
            continue;
        bool sees = visible(m->x, m->y);
        if (sees)
            m->awake = true;
        if (!m->awake)
            continue;
        int dx = (gs->px > m->x) - (gs->px < m->x), dy = (gs->py > m->y) - (gs->py < m->y);
        if (abs(gs->px - m->x) <= 1 && abs(gs->py - m->y) <= 1) {
            hit_player(m);
            continue;
        }
        if (!sees && rnd(3))
            continue;                            /* lost sight: wanders */
        /* step towards the player; try the diagonal, then each axis */
        int tries[3][2] = {{dx, dy}, {dx, 0}, {0, dy}};
        for (int t = 0; t < 3; t++) {
            int nx = m->x + tries[t][0], ny = m->y + tries[t][1];
            if ((tries[t][0] || tries[t][1]) && gs->map[ny][nx] != T_ROCK && free_spot(nx, ny)) {
                m->x = (uint8_t)nx;
                m->y = (uint8_t)ny;
                break;
            }
        }
    }
}

static void attack(mon_t *m)
{
    int dmg = gs->att + rnd(4) - kinds[m->kind].def;
    if (rnd(10) == 0)
        dmg = 0;
    if (dmg <= 0) {
        msg("You miss the %s.", kinds[m->kind].name);
        return;
    }
    m->hp = (int8_t)(m->hp - dmg);
    m->awake = true;
    if (m->hp > 0) {
        msg("You hit the %s.", kinds[m->kind].name);
        return;
    }
    msg("You kill the %s.", kinds[m->kind].name);
    gs->xp = (int16_t)(gs->xp + kinds[m->kind].xp);
    while (gs->xp >= gs->level * gs->level * 10) {
        gs->level++;
        gs->maxhp = (int16_t)(gs->maxhp + 5);
        gs->hp = (int16_t)(gs->hp + 5);
        gs->att++;
        msg("You feel stronger: level %d.", gs->level);
        sys_beep(1500, 60);
    }
}

static void turn_done(void)
{
    gs->turns++;
    if (gs->turns % 12 == 0 && gs->hp < gs->maxhp)
        gs->hp++;
    monsters_act();
    if (!gs->over)
        update_seen();
}

static void pick_up(void)
{
    for (int i = 0; i < NITEM; i++) {
        thing_t *t = &gs->thing[i];
        if (!t->kind || t->x != gs->px || t->y != gs->py)
            continue;
        switch (t->kind) {
        case 1: gs->gold = (int16_t)(gs->gold + t->power); msg("%d gold pieces.", t->power); break;
        case 2: gs->potions++; msg("A healing potion (q to drink)."); break;
        case 3:
            if (t->power > gs->att - 2) {
                msg("A better sword: attack %d.", t->power + 2);
                gs->att = (int16_t)(t->power + 2 + (gs->level - 1));
            } else
                msg("A sword, no better than yours. You leave it.");
            break;
        case 4:
            if (t->power > gs->def) {
                gs->def = t->power;
                msg("Better armour: defence %d.", gs->def);
            } else
                msg("Armour, no better than yours. You leave it.");
            break;
        case 5:
            gs->amulet = true;
            msg("The Amulet of Dawn! Now climb back up.");
            sys_beep(2000, 200);
            break;
        }
        t->kind = 0;
        return;
    }
    msg("There is nothing here.");
}

static void move_player(int dx, int dy)
{
    int nx = gs->px + dx, ny = gs->py + dy;
    if (nx < 0 || ny < 0 || nx >= MW || ny >= MH)
        return;
    for (int i = 0; i < NMON; i++)
        if (gs->mon[i].hp > 0 && gs->mon[i].x == nx && gs->mon[i].y == ny) {
            attack(&gs->mon[i]);
            turn_done();
            return;
        }
    if (gs->map[ny][nx] == T_ROCK)
        return;
    gs->px = (uint8_t)nx;
    gs->py = (uint8_t)ny;
    for (int i = 0; i < NITEM; i++)
        if (gs->thing[i].kind && gs->thing[i].x == nx && gs->thing[i].y == ny) {
            pick_up();                           /* walking over things picks them up */
            break;
        }
    if (gs->map[ny][nx] == T_DOWN)
        msg("Stairs down (>).");
    else if (gs->map[ny][nx] == T_UP)
        msg(gs->depth == 1 ? "The way out (<)." : "Stairs up (<).");
    turn_done();
}

static bool save_game(void)
{
    if (!active || gs->over)
        return false;
    vfs_mkdirs(HOME "/games");
    return vfs_write_all(SAVE_FILE, gs, sizeof *gs) == 0;
}

static void dungeon_start(void)
{
    gs = game_mem(sizeof *gs);
    active = true;
    if (vfs_read_all(SAVE_FILE, gs, sizeof *gs) == (long)sizeof *gs && !gs->over && gs->depth >= 1) {
        msg("Welcome back to the Deep Halls.");
        return;
    }
    memset(gs, 0, sizeof *gs);
    gs->depth = gs->deepest = 1;
    gs->hp = gs->maxhp = 20;
    gs->att = 3;
    gs->def = 0;
    gs->level = 1;
    new_level(true);
    update_seen();
    msg("Find the Amulet of Dawn on level %d and bring it back up. Good luck.", LAST_DEPTH);
}

static void dungeon_key(int key)
{
    if (gs->over)
        return;
    switch (key) {
    case KEY_ESC:
        save_game();
        active = false;
        game_quit();
        return;
    case KEY_UP: move_player(0, -1); break;
    case KEY_DOWN: move_player(0, 1); break;
    case KEY_LEFT: move_player(-1, 0); break;
    case KEY_RIGHT: move_player(1, 0); break;
    case KEY_HOME: case 'y': move_player(-1, -1); break;   /* Fn+arrows give Home/End/PgUp/PgDn: diagonals */
    case KEY_PGUP: case 'u': move_player(1, -1); break;
    case KEY_END: case 'b': move_player(-1, 1); break;
    case KEY_PGDN: case 'n': move_player(1, 1); break;
    case '.': case ' ': turn_done(); break;
    case 'g': case ',': pick_up(); turn_done(); break;
    case 'q':
        if (gs->potions) {
            gs->potions--;
            gs->hp = (int16_t)MIN(gs->maxhp, gs->hp + 10 + gs->maxhp / 4);
            msg("You feel better.");
            turn_done();
        } else
            msg("You have no potions.");
        break;
    case '>':
        if (gs->map[gs->py][gs->px] != T_DOWN) {
            msg("There are no stairs down here.");
            break;
        }
        gs->depth++;
        if (gs->depth > gs->deepest)
            gs->deepest = gs->depth;
        new_level(true);
        update_seen();
        msg("Level %d.%s", gs->depth, gs->depth == LAST_DEPTH ? " The air is very still." : "");
        break;
    case '<':
        if (gs->map[gs->py][gs->px] != T_UP) {
            msg("There are no stairs up here.");
            break;
        }
        if (gs->depth == 1) {
            if (gs->amulet)
                end_game(true);
            else
                msg("You can't leave without the Amulet.");
            break;
        }
        gs->depth--;
        new_level(false);
        update_seen();
        msg("Level %d.", gs->depth);
        break;
    }
}

static void dungeon_draw(void)
{
    int top = term_app_top(), x0 = (TERM_COLS - MW) / 2, y0 = top + 2;
    term_puts(0, top, A_NORMAL, gs->msg[0]);
    term_puts(0, top + 1, A_BRIGHT, gs->msg[1]);
    for (int y = 0; y < MH; y++)
        for (int x = 0; x < MW; x++) {
            if (!gs->seen[y][x])
                continue;
            bool vis = visible(x, y);
            static const char tile[] = {' ', '.', '>', '<', '+'};
            uint8_t ch = (uint8_t)tile[gs->map[y][x]];
            if (gs->map[y][x] == T_ROCK) {
                /* walls: rock next to floor */
                bool edge = false;
                for (int dy = -1; dy <= 1 && !edge; dy++)
                    for (int dx = -1; dx <= 1; dx++) {
                        int nx = x + dx, ny = y + dy;
                        if (nx >= 0 && ny >= 0 && nx < MW && ny < MH && gs->map[ny][nx] != T_ROCK)
                            edge = true;
                    }
                if (!edge)
                    continue;
                ch = 0xB1;
            }
            term_put(x0 + x, y0 + y, ch, vis ? A_NORMAL : A_FAINT);
        }
    for (int i = 0; i < NITEM; i++) {
        thing_t *t = &gs->thing[i];
        if (t->kind && gs->seen[t->y][t->x]) {
            static const char tc[] = {0, '$', '!', ')', '[', '"'};
            term_put(x0 + t->x, y0 + t->y, (uint8_t)tc[t->kind], visible(t->x, t->y) ? A_BRIGHT : A_DIM);
        }
    }
    for (int i = 0; i < NMON; i++) {
        mon_t *m = &gs->mon[i];
        if (m->hp > 0 && visible(m->x, m->y))
            term_put(x0 + m->x, y0 + m->y, (uint8_t)kinds[m->kind].ch, A_BRIGHT);
    }
    term_put(x0 + gs->px, y0 + gs->py, '@', A_INVERSE);
    term_printf(0, y0 + MH, A_NORMAL, "Level %d   HP %d/%d   Att %d  Def %d   XL %d   Gold %d   Potions %d%s", gs->depth,
                gs->hp, gs->maxhp, gs->att, gs->def, gs->level, gs->gold, gs->potions, gs->amulet ? "   AMULET" : "");
    app_footer("Arrows Move/fight|Fn+arrows Diagonal|> < Stairs|g Get|q Potion|. Wait|Esc Leave");
}

static bool dungeon_save(void) { return save_game(); }

const game_t game_dungeon = {
    .name = "Dungeon", .blurb = "Roguelike: fetch the Amulet of Dawn from level 8",
    .start = dungeon_start, .key = dungeon_key, .draw = dungeon_draw, .save = dungeon_save,
};
