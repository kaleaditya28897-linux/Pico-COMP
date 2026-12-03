/* Logical key codes shared by every app.
 *
 * A key is an int: printable characters are their CP437/ASCII value (32..126), everything else is a
 * KEY_* code >= 0x100. Modifier bits are OR-ed in: Ctrl and Alt on any key, Shift only on non-printing
 * keys (Shift+a is simply 'A'). The physical keyboard (75 keys, firmware/common/keymap.h) has an Fn
 * layer for the keys it lacks: Fn+arrows = Home/End/PgUp/PgDn, Fn+/ = '\', Fn+Shift+/ = '|',
 * Fn+Bksp = Insert. Hotkeys (what each F-key and Fn combination does) live in hotkeys.c, the single
 * source for the printed hotkey sticker.
 */
#ifndef COMP_KEYS_H
#define COMP_KEYS_H

enum {
    KEY_NONE = 0,
    KEY_BACKSPACE = 0x08,
    KEY_TAB = 0x09,
    KEY_ENTER = 0x0D,
    KEY_ESC = 0x1B,

    KEY_UP = 0x100, KEY_DOWN, KEY_LEFT, KEY_RIGHT,
    KEY_HOME, KEY_END, KEY_PGUP, KEY_PGDN,
    KEY_INSERT, KEY_DELETE,
    KEY_F1, KEY_F2, KEY_F3, KEY_F4, KEY_F5, KEY_F6,
    KEY_F7, KEY_F8, KEY_F9, KEY_F10, KEY_F11, KEY_F12,
    KEY_POWER,          /* short press of the power button */
    KEY_SPECIAL_END,

    KEY_SHIFT = 0x1000,
    KEY_CTRL = 0x2000,
    KEY_ALT = 0x4000,
    KEY_FN = 0x8000,    /* only seen by the hotkey layer (Fn+F-keys); apps get the translated key */
    KEY_MODS = KEY_SHIFT | KEY_CTRL | KEY_ALT | KEY_FN,
};

#define KEY_BASE(k) ((k) & ~KEY_MODS)
#define KEY_IS_CHAR(k) ((k) >= 32 && (k) < 256 && (k) != 127)
#define KEY_CTRL_(c) (KEY_CTRL | (c))      /* KEY_CTRL_('s'): lower-case letter */

const char *key_name(int key);             /* "Ctrl+S", "F5", "Fn+Up": for help screens and the sticker */

#endif
