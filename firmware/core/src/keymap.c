/* Matrix events to key codes (see keymap.h). */
#include "comp/keymap.h"
#include "comp/keys.h"

static int8_t mods[4];             /* how many of each modifier are held: shift, ctrl, alt, fn */
static int held_row = -1, held_col = -1, held_key;
static uint32_t repeat_at;

void keymap_reset(void)
{
    for (int i = 0; i < 4; i++)
        mods[i] = 0;
    held_row = held_col = -1;
    held_key = 0;
}

static bool shift(void) { return mods[0] > 0; }
static bool ctrl(void) { return mods[1] > 0; }
static bool alt(void) { return mods[2] > 0; }
static bool fn(void) { return mods[3] > 0; }

static int translate(const keymap_entry_t *e)
{
    int base = e->base;
    if (fn()) {
        switch (base) {
        case KEY_LEFT: base = KEY_HOME; break;
        case KEY_RIGHT: base = KEY_END; break;
        case KEY_UP: base = KEY_PGUP; break;
        case KEY_DOWN: base = KEY_PGDN; break;
        case KEY_BACKSPACE: base = KEY_INSERT; break;
        case '/': return (shift() ? '|' : '\\') | (ctrl() ? KEY_CTRL : 0) | (alt() ? KEY_ALT : 0);
        default:
            return KEY_FN | base;              /* Fn+F-keys, Fn+Esc: hotkeys */
        }
    }
    if (base >= 32 && base < 127) {            /* a printing key */
        int c = shift() ? e->shift : base;
        if (ctrl())
            return KEY_CTRL | (alt() ? KEY_ALT : 0) | c;
        if (alt())
            return KEY_ALT | c;
        return c;
    }
    return base | (shift() ? KEY_SHIFT : 0) | (ctrl() ? KEY_CTRL : 0) | (alt() ? KEY_ALT : 0);
}

int keymap_event(int row, int col, bool down, uint32_t now_ms)
{
    if (row < 0 || row >= keymap_rows || col < 0 || col >= keymap_cols)
        return 0;
    const keymap_entry_t *e = &keymap_table[row][col];
    if (e->base < 0) {                         /* a modifier */
        int i = -e->base - 1;
        mods[i] = (int8_t)(mods[i] + (down ? 1 : -1));
        if (mods[i] < 0)
            mods[i] = 0;
        return 0;
    }
    if (!e->base)
        return 0;
    if (!down) {
        if (row == held_row && col == held_col)
            held_row = held_col = -1;
        return 0;
    }
    int k = translate(e);
    held_row = row;
    held_col = col;
    held_key = (k & KEY_FN) || KEY_BASE(k) == KEY_ESC ? 0 : k;   /* hotkeys and Esc do not repeat */
    repeat_at = now_ms + KEYMAP_REPEAT_DELAY;
    return k;
}

int keymap_repeat(uint32_t now_ms)
{
    if (held_row < 0 || !held_key || (int32_t)(now_ms - repeat_at) < 0)
        return 0;
    repeat_at = now_ms + KEYMAP_REPEAT_RATE;
    return held_key;
}
