/* Games. */
#include "comp/util.h"
#include "comp/vfs.h"
#include "test.h"

TEST(adventure_walkthrough_wins)
{
    app_open("games", "Lighthouse");
    run(2);
    CHECK(screen_has("Storm beach"));
    static const char *const walk[] = {
        "x boat", "take tin", "n", "w", "open drawer", "take knife", "take can", "open tin", "e", "s", "e",
        "x crab", "take key", "give sardines to crab", "take key", "w", "n", "w", "open chest", "take all",
        "e", "n", "e", "n", "take spade", "take lantern", "s", "dig", "take key", "w", "open door", "n",
        "u", "light lantern", "fill can", "u", "u", "fill lamp", "light lamp", NULL};
    for (int i = 0; walk[i]; i++) {
        keys(walk[i]);
        key(KEY_ENTER);
    }
    CHECK(screen_has("You have saved the ship. Score 100 of 100"));
    CHECK(cfg_get_int("hs_lighthouse", 0) == 100);
}

TEST(adventure_saves_and_resumes)
{
    app_open("games", "Lighthouse");
    run(2);
    keys("n\n");
    CHECK(screen_has("Cliff path"));
    key(KEY_ESC);                                /* back to the list; saved */
    CHECK(screen_has("G A M E S"));
    app_open("games", "Lighthouse");
    run(2);
    CHECK(screen_has("Welcome back"));
    CHECK(screen_has("Cliff path"));
    keys("frobnicate\n");
    CHECK(screen_has("I don't understand"));
}

TEST(snake_plays_and_ends)
{
    app_open("games", "Snake");
    run(2);
    CHECK(screen_has("Score 0"));
    run(20 * 50);                                /* runs into the right wall in a few seconds */
    CHECK(screen_has("Game over"));
    key(KEY_ENTER);
    CHECK(screen_has("G A M E S"));
}

TEST(blocks_fall_and_stack)
{
    app_open("games", "Blocks");
    run(2);
    CHECK(screen_has("Next"));
    for (int i = 0; i < 200 && !screen_has("Game over"); i++)
        key(' ');                                /* hard drops pile up until the well is full */
    CHECK(screen_has("Game over"));
    CHECK(cfg_get_int("hs_blocks", 0) > 0);
}

TEST(dungeon_starts_moves_and_saves)
{
    app_open("games", "Dungeon");
    run(2);
    CHECK(screen_has("Level 1   HP 20/20"));
    CHECK(screen_has("@"));
    for (int i = 0; i < 30; i++)
        key(i % 4 == 0 ? KEY_RIGHT : i % 4 == 1 ? KEY_DOWN : i % 4 == 2 ? KEY_LEFT : KEY_UP);
    key(KEY_ESC);
    vfs_entry_t e;
    CHECK(vfs_stat("/emmc/games/dungeon.sav", &e) == 0 || cfg_get_int("hs_dungeon", 0) > 0);
}

TEST(typing_lesson_scores)
{
    app_open("typing", NULL);
    run(2);
    CHECK(select_item("Sentences"));
    key(KEY_ENTER);
    const char *t = "A quick brown fox jumps over the lazy dog. Pack my box with five dozen liquor jugs. "
                    "How vexingly quick daft zebras jump. The five boxing wizards jump quickly.";
    key('B');                                    /* one mistake, then fixed */
    key(KEY_BACKSPACE);
    for (const char *p = t; *p; p++) {
        key(*p);
        run(4);                                  /* about 80 ms a key */
    }
    CHECK(screen_has("Finished:"));
    CHECK(screen_has("99% accurate"));
    int best = cfg_get_int("typing_19", 0);      /* lesson 20, Sentences: the best result is kept */
    CHECK(best > 30 && best < 200);
    char shown[24];
    snprintf(shown, sizeof shown, "%d wpm", best);
    CHECK(screen_has(shown));
}
