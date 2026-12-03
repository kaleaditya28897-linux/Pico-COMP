/* Keyboard matrix to key codes. The NET MCU scans the 6 x 14 matrix and sends raw key-down / key-up
 * events (row, column) over the link; the UI MCU turns them into KEY_* codes here, with the modifiers,
 * the Fn layer (Fn+arrows = Home/End/PgUp/PgDn, Fn+/ = '\', Fn+Shift+/ = '|', Fn+Bksp = Insert, Fn+F-key
 * and Fn+Esc = hotkeys) and auto-repeat. Portable, so the host tests drive it too. */
#ifndef COMP_KEYMAP_H
#define COMP_KEYMAP_H

#include <stdbool.h>
#include <stdint.h>

enum { KM_SHIFT = -1, KM_CTRL = -2, KM_ALT = -3, KM_FN = -4 };   /* modifier keys in the table */

typedef struct {
    int base, shift;
} keymap_entry_t;

extern const keymap_entry_t keymap_table[6][14];   /* keymap_table.c (generated) */
extern const int keymap_rows, keymap_cols;

#define KEYMAP_REPEAT_DELAY 450
#define KEYMAP_REPEAT_RATE 40

void keymap_reset(void);
/* a matrix event: returns the key it produces (0 for modifiers and releases) */
int keymap_event(int row, int col, bool down, uint32_t now_ms);
/* auto-repeat of the last key while it is held: returns the key to repeat now, or 0 */
int keymap_repeat(uint32_t now_ms);

#endif
