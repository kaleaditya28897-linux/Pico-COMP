/* Keyboard matrix decoding (keymap.c + the table generated from matrix.csv). */
#include "comp/keymap.h"
#include "test.h"

/* positions from hardware/keyboard/matrix.csv */
#define K_A 3, 1
#define K_S 3, 2
#define K_SLASH 4, 10
#define K_1 1, 1
#define K_LSHIFT 4, 0
#define K_RSHIFT 4, 12
#define K_LCTRL 3, 0
#define K_FN 5, 1
#define K_ALT 5, 2
#define K_UP 4, 11
#define K_LEFT 5, 5
#define K_BKSP 1, 13
#define K_F2 0, 2
#define K_ESC 0, 0
#define K_TAB 2, 0

static int press(int r, int c) { int k = keymap_event(r, c, true, 0); keymap_event(r, c, false, 0); return k; }

TEST(keymap_layers)
{
    keymap_reset();
    CHECK(press(K_A) == 'a');
    CHECK(press(K_1) == '1');
    keymap_event(K_RSHIFT, true, 0);
    CHECK(press(K_A) == 'A');
    CHECK(press(K_1) == '!');
    CHECK(press(K_SLASH) == '?');
    CHECK(press(K_TAB) == (KEY_SHIFT | KEY_TAB));
    keymap_event(K_RSHIFT, false, 0);
    keymap_event(K_LCTRL, true, 0);
    CHECK(press(K_S) == KEY_CTRL_('s'));
    CHECK(press(K_UP) == (KEY_CTRL | KEY_UP));
    keymap_event(K_LCTRL, false, 0);
    keymap_event(K_ALT, true, 0);
    CHECK(press(K_UP) == (KEY_ALT | KEY_UP));
    keymap_event(K_ALT, false, 0);
    keymap_event(K_FN, true, 0);
    CHECK(press(K_LEFT) == KEY_HOME);
    CHECK(press(K_UP) == KEY_PGUP);
    CHECK(press(K_SLASH) == '\\');
    CHECK(press(K_BKSP) == KEY_INSERT);
    CHECK(press(K_F2) == (KEY_FN | KEY_F2));
    CHECK(press(K_ESC) == (KEY_FN | KEY_ESC));
    keymap_event(K_LSHIFT, true, 0);
    CHECK(press(K_SLASH) == '|');
    CHECK(press(K_LEFT) == (KEY_SHIFT | KEY_HOME));
    keymap_event(K_LSHIFT, false, 0);
    keymap_event(K_FN, false, 0);
    CHECK(press(K_LEFT) == KEY_LEFT);
    /* both shifts: releasing one keeps the other */
    keymap_event(K_LSHIFT, true, 0);
    keymap_event(K_RSHIFT, true, 0);
    keymap_event(K_LSHIFT, false, 0);
    CHECK(press(K_A) == 'A');
    keymap_event(K_RSHIFT, false, 0);
    CHECK(press(K_A) == 'a');
}

TEST(keymap_auto_repeat)
{
    keymap_reset();
    CHECK(keymap_event(K_A, true, 1000) == 'a');
    CHECK(keymap_repeat(1000 + KEYMAP_REPEAT_DELAY - 1) == 0);
    CHECK(keymap_repeat(1000 + KEYMAP_REPEAT_DELAY) == 'a');
    CHECK(keymap_repeat(1000 + KEYMAP_REPEAT_DELAY + 1) == 0);
    CHECK(keymap_repeat(1000 + KEYMAP_REPEAT_DELAY + KEYMAP_REPEAT_RATE) == 'a');
    keymap_event(K_S, true, 2000);              /* rollover: the newest key repeats */
    keymap_event(K_A, false, 2001);
    CHECK(keymap_repeat(2000 + KEYMAP_REPEAT_DELAY) == 's');
    keymap_event(K_S, false, 3000);
    CHECK(keymap_repeat(9000) == 0);
    keymap_event(K_FN, true, 0);                /* hotkeys do not repeat */
    keymap_event(K_F2, true, 0);
    CHECK(keymap_repeat(5000) == 0);
}
