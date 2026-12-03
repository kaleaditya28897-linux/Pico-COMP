/* Adventure: "The Dark Light" -- an original text adventure.
 *
 * A storm, a ship heading for the rocks, and a lighthouse that has gone dark. Type short commands:
 * LOOK, GO NORTH (or N), TAKE LAMP, OPEN CHEST, GIVE SARDINES TO CRAB, INVENTORY (I), SAVE, LOAD.
 * The game saves itself when you leave Games and carries on next time. */
#include <ctype.h>
#include <stdio.h>
#include <string.h>

#include "comp/app.h"
#include "comp/keys.h"
#include "comp/term.h"
#include "comp/ui.h"
#include "comp/util.h"
#include "comp/vfs.h"
#include "game.h"

void game_quit(void);

#define SAVE_FILE HOME "/games/lighthouse.sav"

/* ---------- world ---------- */

enum { BEACH, PATH, HUT, ROCKS, DOOR, GARDEN, SHED, GROUND, STAIRS, STORE, LAMPROOM, NROOMS };
enum { N, S, E, W, U, D, NDIRS };
static const char *const dir_names[] = {"north", "south", "east", "west", "up", "down"};

typedef struct {
    const char *name;
    const char *desc;
    int8_t exits[NDIRS];
} room_t;

static const room_t rooms[NROOMS] = {
    [BEACH] = {"Storm beach",
               "Rain hammers a narrow beach. Waves boom against the rocks to the east, and a wrecked rowing "
               "boat lies half buried in the sand. A path climbs north towards the lighthouse. Out at sea a "
               "ship's lights pitch in the dark, too close to the shore.",
               {PATH, -1, ROCKS, -1, -1, -1}},
    [PATH] = {"Cliff path",
              "A muddy path along the cliff top. The lighthouse looms to the north, its great lamp dark. A "
              "fisherman's hut huddles to the west; the beach is below to the south.",
              {DOOR, BEACH, -1, HUT, -1, -1}},
    [HUT] = {"Fisherman's hut",
             "One room that smells of tar and fish. Nets hang from the beams over a scrubbed table with a "
             "drawer. In the corner stands a sea chest.",
             {-1, -1, PATH, -1, -1, -1}},
    [ROCKS] = {"Rock pools",
               "Slippery rocks and pools left by the tide. Spray soaks everything. The beach is back to the west.",
               {-1, -1, -1, BEACH, -1, -1}},
    [DOOR] = {"Lighthouse door",
              "The white tower rises into the storm. Its iron door is shut fast. A gate to the east opens on a "
              "walled garden; the path runs back south.",
              {GROUND, PATH, GARDEN, -1, -1, -1}},
    [GARDEN] = {"Keeper's garden",
                "Cabbages and nettles, flattened by the wind. An old stone well stands in the middle, and a tarred "
                "shed leans against the north wall.",
                {SHED, -1, -1, DOOR, -1, -1}},
    [SHED] = {"Shed", "Tools, sacking and the smell of paraffin. The garden is to the south.",
              {-1, GARDEN, -1, -1, -1, -1}},
    [GROUND] = {"Inside the lighthouse",
                "A round room at the foot of the tower. An iron stair spirals up into the dark. A big barrel "
                "stands against the wall. The door is south.",
                {-1, DOOR, -1, -1, STAIRS, -1}},
    [STAIRS] = {"Half-way landing",
                "The stair pauses at a small landing. A narrow door leads west into a storeroom. The stair "
                "carries on up, and down.",
                {-1, -1, -1, STORE, LAMPROOM, GROUND}},
    [STORE] = {"Storeroom", "Shelves of spare wicks, rags and paint. A logbook lies open on a stool.",
               {-1, -1, STAIRS, -1, -1, -1}},
    [LAMPROOM] = {"Lamp room",
                  "The top of the tower. Glass on every side, streaming with rain, and in the middle the great "
                  "lamp with its brass oil reservoir. The ship is very close now.",
                  {-1, -1, -1, -1, -1, STAIRS}},
};

enum { CARRIED = -1, NOWHERE = -2 };
enum { I_BOAT, I_TIN, I_KNIFE, I_DRAWER, I_CHEST, I_SMALLKEY, I_CRAB, I_MATCHES, I_MAP, I_SPADE, I_LANTERN,
       I_WELL, I_IRONKEY, I_BARREL, I_CAN, I_LOGBOOK, I_LAMP, I_SARDINES, NITEMS };

typedef struct {
    const char *name;      /* first word is what the parser matches; more words are synonyms */
    const char *desc;
    bool fixed;            /* can't be taken */
} item_t;

static const item_t items[NITEMS] = {
    [I_BOAT] = {"boat rowing", "Its planks are stove in. Something glints under the seat: a tin.", true},
    [I_TIN] = {"tin sardine sardines", "A tin of sardines with no key. You would need a blade to open it.", false},
    [I_KNIFE] = {"knife blade", "A gutting knife, very sharp.", false},
    [I_DRAWER] = {"drawer table", "A table drawer.", true},
    [I_CHEST] = {"chest", "A sea chest with a small brass lock.", true},
    [I_SMALLKEY] = {"key small brass", "A small brass key.", false},
    [I_CRAB] = {"crab", "An enormous crab squats in a pool, guarding something that shines. Its claws click.", true},
    [I_MATCHES] = {"matches box", "A box of storm matches, still dry.", false},
    [I_MAP] = {"map chart paper", "A hand-drawn map of the garden. An X is marked beside the well: \"spare key\".", false},
    [I_SPADE] = {"spade shovel", "A sturdy garden spade.", false},
    [I_LANTERN] = {"lantern", "A storm lantern with a little paraffin in it.", false},
    [I_WELL] = {"well", "An old stone well, long dry. The earth beside it looks soft.", true},
    [I_IRONKEY] = {"key iron big", "A big iron key, wrapped in oilcloth.", false},
    [I_BARREL] = {"barrel", "A barrel of lamp oil with a brass tap.", true},
    [I_CAN] = {"can oilcan", "An empty oil can with a long spout.", false},
    [I_LOGBOOK] = {"logbook book log", "The last entry reads: \"Reservoir low. Fill from the barrel before lighting. "
                                       "Spare door key buried by the well - see map in my chest.\"", true},
    [I_LAMP] = {"lamp reservoir great", "The great lamp. Its reservoir is dry.", true},
    [I_SARDINES] = {"sardines fish", "An open tin of oily sardines. Something would like these.", false},
};

typedef struct {
    int8_t loc[NITEMS];
    uint8_t room;
    bool drawer_open, chest_open, crab_fed, dug, door_open, can_full, lantern_lit, lamp_full, lamp_lit, won;
    int16_t score, moves;
} state_t;

static state_t st;
static const state_t start_state = {
    .loc = {[I_BOAT] = BEACH, [I_TIN] = NOWHERE, [I_KNIFE] = NOWHERE, [I_DRAWER] = HUT, [I_CHEST] = HUT,
            [I_SMALLKEY] = NOWHERE, [I_CRAB] = ROCKS, [I_MATCHES] = NOWHERE, [I_MAP] = NOWHERE, [I_SPADE] = SHED,
            [I_LANTERN] = SHED, [I_WELL] = GARDEN, [I_IRONKEY] = NOWHERE, [I_BARREL] = GROUND, [I_CAN] = HUT,
            [I_LOGBOOK] = STORE, [I_LAMP] = LAMPROOM, [I_SARDINES] = NOWHERE},
    .room = BEACH,
};

/* ---------- console ---------- */

#define CON_LINES 60
static char (*con)[TERM_COLS + 1];  /* [CON_LINES], in game_mem() */
_Static_assert(CON_LINES * (TERM_COLS + 1) <= GAME_MEM, "adventure console");
static int con_head, con_n;
static ui_input_t in;
static bool active;

static void con_line(const char *s)
{
    str_copy(con[(con_head + con_n) % CON_LINES], s, TERM_COLS + 1);
    if (con_n < CON_LINES)
        con_n++;
    else
        con_head = (con_head + 1) % CON_LINES;
}

/* prints a paragraph, word-wrapped to the screen */
static void say(const char *text)
{
    const int w = TERM_COLS - 2;
    const char *p = text;
    while (*p) {
        int len = (int)strlen(p), cut = len;
        if (len > w) {
            cut = w;
            while (cut > 0 && p[cut] != ' ')
                cut--;
            if (cut == 0)
                cut = w;
        }
        char line[TERM_COLS + 1];
        memcpy(line, p, (size_t)cut);
        line[cut] = 0;
        con_line(line);
        p += cut;
        while (*p == ' ')
            p++;
    }
}

static void sayf(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
#include <stdarg.h>
static void sayf(const char *fmt, ...)
{
    char b[400];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(b, sizeof b, fmt, ap);
    va_end(ap);
    say(b);
}

/* ---------- world logic ---------- */

static const char *short_name(int i)
{
    static char b[32];
    const char *n = items[i].name;
    int k = 0;
    while (n[k] && n[k] != ' ' && k < 31) {
        b[k] = n[k];
        k++;
    }
    b[k] = 0;
    return b;
}

static bool dark(void) { return st.room == GROUND || st.room == STAIRS || st.room == STORE; }

static bool can_see(void) { return !dark() || (st.lantern_lit && st.loc[I_LANTERN] == CARRIED); }

static void look(void)
{
    con_line("");
    if (!can_see()) {
        say("It is pitch dark. You can hear the storm on the glass far above.");
        return;
    }
    sayf("%s", rooms[st.room].name);
    say(rooms[st.room].desc);
    if (st.room == ROCKS && st.crab_fed)
        say("The crab is busy with its sardines in the far pool.");
    char here[200] = "";
    for (int i = 0; i < NITEMS; i++)
        if (st.loc[i] == st.room && !items[i].fixed) {
            if (here[0])
                str_cat(here, ", ", sizeof here);
            str_cat(here, "a ", sizeof here);
            str_cat(here, short_name(i), sizeof here);
        }
    if (here[0])
        sayf("You can see %s.", here);
    char ex[80] = "";
    for (int d = 0; d < NDIRS; d++)
        if (rooms[st.room].exits[d] >= 0) {
            if (ex[0])
                str_cat(ex, ", ", sizeof ex);
            str_cat(ex, dir_names[d], sizeof ex);
        }
    sayf("Exits: %s.", ex);
}

static void points(int n, const char *why)
{
    st.score = (int16_t)(st.score + n);
    (void)why;
}

static bool item_named(int i, const char *word)
{
    char names[64];
    str_copy(names, items[i].name, sizeof names);
    char *w[6];
    int n = str_split(names, ' ', w, 6);
    for (int k = 0; k < n; k++)
        if (!strcmp(w[k], word) || (strlen(word) >= 4 && str_starts(w[k], word)))
            return true;
    return false;
}

/* finds an item by any of its words: carried or here first, then (unless need_present) anywhere */
static int find_item(const char *word, bool need_present)
{
    if (!*word)
        return -1;
    for (int i = 0; i < NITEMS; i++)
        if ((st.loc[i] == CARRIED || st.loc[i] == st.room) && item_named(i, word))
            return i;
    if (!need_present)
        for (int i = 0; i < NITEMS; i++)
            if (item_named(i, word))
                return i;
    return -1;
}

/* for TAKE: something lying here beats something already carried */
static int find_here(const char *word)
{
    for (int i = 0; i < NITEMS; i++)
        if (st.loc[i] == st.room && item_named(i, word))
            return i;
    return find_item(word, true);
}

static void go(int d)
{
    int to = rooms[st.room].exits[d];
    if (to < 0) {
        say("You can't go that way.");
        return;
    }
    if (st.room == DOOR && d == N && !st.door_open) {
        say("The iron door is locked.");
        return;
    }
    if (dark() && !can_see() && d == U) {
        say("You grope for the stair in the dark, trip, and think better of it.");
        return;
    }
    st.room = (uint8_t)to;
    look();
}

static void take(int i)
{
    if (i < 0) {
        say("You don't see that here.");
        return;
    }
    if (st.loc[i] == CARRIED) {
        say("You already have it.");
        return;
    }
    if (!can_see()) {
        say("You can't see a thing.");
        return;
    }
    if (i == I_SMALLKEY && !st.crab_fed) {
        say("The crab snaps at your fingers. You snatch your hand back just in time.");
        return;
    }
    if (items[i].fixed) {
        say("That's not something you can carry.");
        return;
    }
    st.loc[i] = CARRIED;
    if (i == I_SMALLKEY)
        points(10, "key");
    say("Taken.");
}

static void examine(int i)
{
    if (i < 0) {
        say("You don't see that here.");
        return;
    }
    if (!can_see()) {
        say("It is too dark to see.");
        return;
    }
    if (i == I_BOAT && st.loc[I_TIN] == NOWHERE && st.loc[I_SARDINES] == NOWHERE) {
        say(items[i].desc);
        st.loc[I_TIN] = BEACH;
        return;
    }
    if (i == I_BOAT) {
        say("Its planks are stove in.");
        return;
    }
    if (i == I_CRAB && st.crab_fed) {
        say("The crab is happily eating sardines.");
        return;
    }
    if (i == I_CRAB && st.loc[I_SMALLKEY] == NOWHERE) {
        say(items[i].desc);
        st.loc[I_SMALLKEY] = ROCKS;
        return;
    }
    if (i == I_LAMP && st.lamp_full)
        say(st.lamp_lit ? "The great lamp blazes out over the sea." : "The reservoir is full of oil.");
    else if (i == I_CAN && st.can_full)
        say("The can is full of lamp oil.");
    else if (i == I_LANTERN && st.lantern_lit)
        say("The lantern burns with a steady yellow light.");
    else if (i == I_WELL && st.dug)
        say("An old stone well. Someone has been digging beside it.");
    else
        say(items[i].desc);
}

static void open_thing(int i)
{
    if (i == I_DRAWER) {
        if (st.drawer_open)
            say("It's already open.");
        else {
            st.drawer_open = true;
            st.loc[I_KNIFE] = HUT;
            say("You pull the drawer open. Inside is a gutting knife.");
        }
    } else if (i == I_CHEST) {
        if (st.chest_open)
            say("It's already open.");
        else if (st.loc[I_SMALLKEY] != CARRIED)
            say("It's locked. The lock is small and brass.");
        else {
            st.chest_open = true;
            st.loc[I_MATCHES] = HUT;
            st.loc[I_MAP] = HUT;
            points(10, "chest");
            say("The small key turns. In the chest are a box of matches and a folded map.");
        }
    } else if (i == I_TIN) {
        if (st.loc[I_KNIFE] != CARRIED)
            say("You can't open it with your fingers. A blade would do it.");
        else {
            st.loc[I_TIN] = NOWHERE;
            st.loc[I_SARDINES] = CARRIED;
            points(10, "tin");
            say("You lever the lid off with the knife. Sardines, in oil.");
        }
    } else if (st.room == DOOR && (i < 0 || i == I_IRONKEY)) {
        if (st.door_open)
            say("It's open.");
        else if (st.loc[I_IRONKEY] != CARRIED)
            say("The iron door is locked.");
        else {
            st.door_open = true;
            points(10, "door");
            say("The iron key grinds round and the door swings in.");
        }
    } else
        say("You can't open that.");
}

static void give(int i, int to)
{
    if (i != I_SARDINES || st.loc[I_SARDINES] != CARRIED) {
        say(i < 0 ? "Give what?" : "Nobody wants that.");
        return;
    }
    if (st.room != ROCKS || (to >= 0 && to != I_CRAB)) {
        say("There's no one here who wants them.");
        return;
    }
    st.loc[I_SARDINES] = NOWHERE;
    st.crab_fed = true;
    if (st.loc[I_SMALLKEY] == NOWHERE)
        st.loc[I_SMALLKEY] = ROCKS;
    say("You toss the sardines into the far pool. The crab scuttles after them, leaving behind a small "
        "brass key.");
}

static void dig(void)
{
    if (st.loc[I_SPADE] != CARRIED) {
        say("You scrape at the ground with your hands. Hopeless.");
        return;
    }
    if (st.room != GARDEN || st.dug) {
        say(st.dug ? "You've dug there already." : "You dig a hole, find nothing, and fill it in again.");
        return;
    }
    st.dug = true;
    st.loc[I_IRONKEY] = GARDEN;
    points(10, "dig");
    say("Beside the well the spade strikes something: a bundle of oilcloth. Inside is a big iron key.");
}

static void fill(int i)
{
    if (i == I_CAN || (i < 0 && st.loc[I_CAN] == CARRIED && st.room == GROUND)) {
        if (st.loc[I_CAN] != CARRIED)
            say("You aren't carrying anything to fill.");
        else if (st.room != GROUND || !can_see())
            say("There's nothing here to fill it from.");
        else if (st.can_full)
            say("It's already full.");
        else {
            st.can_full = true;
            points(10, "oil");
            say("You fill the can from the barrel's tap.");
        }
    } else if (i == I_LAMP) {
        if (st.room != LAMPROOM)
            say("You don't see that here.");
        else if (!st.can_full || st.loc[I_CAN] != CARRIED)
            say("You have nothing to fill it with.");
        else {
            st.can_full = false;
            st.lamp_full = true;
            points(10, "lamp oil");
            say("You pour the oil into the reservoir until it brims.");
        }
    } else
        say("You can't fill that.");
}

static void light(int i)
{
    if (st.loc[I_MATCHES] != CARRIED) {
        say("You have nothing to light it with.");
        return;
    }
    if (i == I_LANTERN || (i < 0 && st.loc[I_LANTERN] == CARRIED && st.room != LAMPROOM)) {
        if (st.loc[I_LANTERN] != CARRIED)
            say("You aren't carrying a lantern.");
        else if (st.lantern_lit)
            say("It's already lit.");
        else {
            st.lantern_lit = true;
            points(10, "lantern");
            say("You strike a match and the lantern flares into life.");
            if (dark())
                look();
        }
    } else if (i == I_LAMP || (i < 0 && st.room == LAMPROOM)) {
        if (st.room != LAMPROOM)
            say("You don't see that here.");
        else if (!st.lamp_full)
            say("The match flares and dies. The reservoir is dry: it needs oil first.");
        else {
            st.lamp_lit = true;
            st.won = true;
            points(20, "the light");
            con_line("");
            say("The wick catches. Light pours from the great lens and sweeps out across the water. Far "
                "below, the ship's lights swing hard about and claw away from the rocks into open sea.");
            con_line("");
            sayf("You have saved the ship. Score %d of 100, in %d moves. Press Esc.", st.score, st.moves);
            high_score_submit("lighthouse", st.score);
            vfs_remove(SAVE_FILE);
        }
    } else
        say("You can't light that.");
}

static void inventory(void)
{
    char b[200] = "";
    for (int i = 0; i < NITEMS; i++)
        if (st.loc[i] == CARRIED) {
            if (b[0])
                str_cat(b, ", ", sizeof b);
            str_cat(b, "a ", sizeof b);
            str_cat(b, short_name(i), sizeof b);
            if (i == I_CAN && st.can_full)
                str_cat(b, " (full)", sizeof b);
            if (i == I_LANTERN && st.lantern_lit)
                str_cat(b, " (lit)", sizeof b);
        }
    sayf("You are carrying %s.", b[0] ? b : "nothing");
}

static bool save_game(void)
{
    if (!active || st.won)
        return false;
    vfs_mkdirs(HOME "/games");
    return vfs_write_all(SAVE_FILE, &st, sizeof st) == 0;
}

static bool load_game(void)
{
    state_t t;
    if (vfs_read_all(SAVE_FILE, &t, sizeof t) != (long)sizeof t || t.room >= NROOMS)
        return false;
    st = t;
    return true;
}

static const char *const help_text =
    "Type commands like: LOOK, N/S/E/W/UP/DOWN, TAKE KNIFE, DROP MAP, EXAMINE BOAT (X BOAT), OPEN DRAWER, "
    "GIVE FISH TO CRAB, DIG, FILL CAN, LIGHT LANTERN, READ LOGBOOK, INVENTORY (I), SCORE, SAVE, LOAD. "
    "Esc leaves; the game is saved and carries on next time.";

static void command(char *line)
{
    char *w[6];
    for (char *p = line; *p; p++)
        *p = (char)tolower((unsigned char)*p);
    int n = str_split(line, ' ', w, 6);
    /* drop little words */
    int k = 0;
    for (int i = 0; i < n; i++)
        if (*w[i] && strcmp(w[i], "the") && strcmp(w[i], "a") && strcmp(w[i], "an") && strcmp(w[i], "at") &&
            strcmp(w[i], "with"))
            w[k++] = w[i];
    n = k;
    if (!n)
        return;
    const char *v = w[0], *o = n > 1 ? w[1] : "";
    if (st.won) {
        say("The ship is safe. Press Esc to leave, or type RESTART.");
        if (!strcmp(v, "restart")) {
            st = start_state;
            look();
        }
        return;
    }
    st.moves++;
    static const char *const dshort[] = {"n", "s", "e", "w", "u", "d"};
    for (int d = 0; d < NDIRS; d++)
        if (!strcmp(v, dshort[d]) || !strcmp(v, dir_names[d]) ||
            ((!strcmp(v, "go") || !strcmp(v, "walk") || !strcmp(v, "climb")) &&
             (!strcmp(o, dshort[d]) || !strcmp(o, dir_names[d])))) {
            go(d);
            return;
        }
    if (!strcmp(v, "in") || !strcmp(v, "enter")) {
        go(st.room == DOOR ? N : st.room == GARDEN ? N : st.room == PATH ? W : N);
        return;
    }
    if (!strcmp(v, "out") || !strcmp(v, "leave")) {
        go(st.room == GROUND ? S : st.room == SHED ? S : st.room == HUT ? E : st.room == STORE ? E : S);
        return;
    }
    if (!strcmp(v, "look") || !strcmp(v, "l")) {
        if (*o && strcmp(o, "around"))
            examine(find_item(o, true));
        else
            look();
    } else if (!strcmp(v, "examine") || !strcmp(v, "x") || !strcmp(v, "read") || !strcmp(v, "search"))
        examine(find_item(o, true));
    else if (!strcmp(v, "take") || !strcmp(v, "get") || !strcmp(v, "pick")) {
        if (!strcmp(o, "up") && n > 2)
            o = w[2];
        if (!strcmp(o, "all")) {
            bool any = false;
            for (int i = 0; i < NITEMS; i++)
                if (st.loc[i] == st.room && !items[i].fixed && !(i == I_SMALLKEY && !st.crab_fed)) {
                    st.loc[i] = CARRIED;
                    sayf("%s: taken.", short_name(i));
                    any = true;
                }
            if (!any)
                say("There's nothing here to take.");
        } else
            take(find_here(o));
    } else if (!strcmp(v, "drop") || !strcmp(v, "put")) {
        int i = find_item(o, false);
        if (i < 0 || st.loc[i] != CARRIED)
            say("You aren't carrying that.");
        else {
            st.loc[i] = (int8_t)st.room;
            say("Dropped.");
        }
    } else if (!strcmp(v, "inventory") || !strcmp(v, "i") || !strcmp(v, "inv"))
        inventory();
    else if (!strcmp(v, "open") || !strcmp(v, "unlock"))
        open_thing(find_item(o, true));
    else if (!strcmp(v, "give") || !strcmp(v, "feed") || !strcmp(v, "throw")) {
        int what = find_item(o, false), to = -1;
        if (!strcmp(v, "feed")) {            /* FEED CRAB (SARDINES) */
            to = what;
            what = I_SARDINES;
        } else
            for (int i = 2; i < n; i++)
                if (strcmp(w[i], "to"))
                    to = find_item(w[i], true);
        give(what, to);
    } else if (!strcmp(v, "dig"))
        dig();
    else if (!strcmp(v, "fill") || !strcmp(v, "pour"))
        fill(find_item(o, false));
    else if (!strcmp(v, "light") || !strcmp(v, "strike"))
        light(!strcmp(o, "match") || !strcmp(o, "matches") ? -1 : find_item(o, false));
    else if (!strcmp(v, "score"))
        sayf("Score %d of 100 in %d moves.", st.score, st.moves);
    else if (!strcmp(v, "save"))
        say(save_game() ? "Saved." : "Could not save.");
    else if (!strcmp(v, "load") || !strcmp(v, "restore")) {
        if (load_game())
            look();
        else
            say("There is no saved game.");
    } else if (!strcmp(v, "restart")) {
        st = start_state;
        look();
    } else if (!strcmp(v, "help") || !strcmp(v, "?"))
        say(help_text);
    else if (!strcmp(v, "wait") || !strcmp(v, "z"))
        say("The storm rages on. The ship drifts closer.");
    else if (!strcmp(v, "swim"))
        say("In this sea? You would be dashed on the rocks.");
    else {
        st.moves--;
        say("I don't understand that. Type HELP for some ideas.");
    }
}

static void adv_start(void)
{
    con = game_mem(sizeof *con * CON_LINES);
    con_head = con_n = 0;
    input_set(&in, "");
    active = true;
    if (load_game()) {
        say("Welcome back.");
        look();
        return;
    }
    st = start_state;
    say("THE DARK LIGHT, an adventure for Pico COMP. Type HELP if you are stuck.");
    look();
}

static void adv_key(int key)
{
    if (key == KEY_ESC) {
        save_game();
        active = false;
        game_quit();
        return;
    }
    if (key == KEY_ENTER) {
        char line[128];
        str_copy(line, in.buf, sizeof line);
        input_set(&in, "");
        char echo[TERM_COLS + 1];
        snprintf(echo, sizeof echo, "> %s", line);
        con_line("");
        con_line(echo);
        command(line);
        return;
    }
    input_key(&in, key);
}

static void adv_draw(void)
{
    int top = term_app_top(), rows = term_app_rows() - 1;
    term_fill(0, top, TERM_COLS, 1, ' ', A_INVERSE);
    term_printf(0, top, A_INVERSE, " %s", can_see() ? rooms[st.room].name : "Darkness");
    term_printf(TERM_COLS - 24, top, A_INVERSE, "Score %3d  Moves %4d", st.score, st.moves);
    int first = con_n > rows - 1 ? con_n - (rows - 1) : 0;
    for (int i = first, y = top + 1; i < con_n; i++, y++)
        term_puts(0, y, A_NORMAL, con[(con_head + i) % CON_LINES]);
    int y = top + rows;
    term_puts(0, y, A_BRIGHT, ">");
    input_draw(&in, 2, y, TERM_COLS - 3, A_BRIGHT, true);
    app_footer("Enter Do it|HELP for ideas|Esc Leave (saves)");
}

static bool adv_save(void) { return save_game(); }

const game_t game_adventure = {
    .name = "Lighthouse", .blurb = "Text adventure: the lamp is dark and a ship is near",
    .start = adv_start, .key = adv_key, .draw = adv_draw, .save = adv_save,
};
