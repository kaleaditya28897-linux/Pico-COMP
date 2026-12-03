/* Shared widgets: scrolling lists, a one-line editor and modal dialogs.
 *
 * Dialogs never block: ui_prompt()/ui_confirm()/ui_choose()/ui_pick_file() open a dialog that the main
 * loop draws over the app and feeds keys to; the callback runs when it closes. While a dialog is up the
 * app gets no keys.
 */
#ifndef COMP_UI_H
#define COMP_UI_H

#include <stdbool.h>
#include <stdint.h>

/* scrolling selection list */
typedef struct {
    int count;      /* items */
    int sel;        /* selected item (-1 none) */
    int top;        /* first visible item */
    int rows;       /* visible rows (set by list_draw) */
} ui_list_t;

bool list_key(ui_list_t *l, int key);          /* arrows/PgUp/PgDn/Home/End; true if handled */
void list_fix(ui_list_t *l);                   /* clamp sel/top after count changed */
/* draws rows; item(i, out, n, &attr) fills the text for item i (attr preset to normal/selected) */
void list_draw(ui_list_t *l, int x, int y, int w, int h,
               void (*item)(int i, char *out, int n, uint8_t *attr, void *ctx), void *ctx);

/* one-line text editor */
typedef struct {
    char buf[256];
    int len, cur, scroll;
    int max;        /* 0 = sizeof buf - 1 */
    bool password;
} ui_input_t;

void input_set(ui_input_t *in, const char *text);
bool input_key(ui_input_t *in, int key);       /* editing keys; Enter/Esc are not consumed */
void input_draw(ui_input_t *in, int x, int y, int w, uint8_t attr, bool focus);

/* modal dialogs */
typedef void (*ui_text_cb)(const char *text, void *ctx);      /* text == NULL: cancelled */
typedef void (*ui_bool_cb)(bool yes, void *ctx);
typedef void (*ui_index_cb)(int index, void *ctx);            /* -1: cancelled */

void ui_prompt(const char *title, const char *initial, ui_text_cb cb, void *ctx);
void ui_password(const char *title, ui_text_cb cb, void *ctx);
void ui_confirm(const char *question, ui_bool_cb cb, void *ctx);
void ui_message(const char *text);                            /* any key closes it */
void ui_choose(const char *title, const char *const *items, int n, int sel, ui_index_cb cb, void *ctx);
/* file chooser: dir to start in, ext filter (".txt" or NULL); "New file..." entry if allow_new */
void ui_pick_file(const char *title, const char *dir, const char *ext, bool allow_new, ui_text_cb cb, void *ctx);

bool ui_dialog_active(void);
void ui_dialog_reset(void);                    /* close every dialog without callbacks (system start) */
bool ui_dialog_key(int key);                   /* main loop: feed a key to the dialog */
void ui_dialog_draw(void);                     /* main loop: draw the dialog on top */

/* helpers */
void ui_center(int y, uint8_t attr, const char *s);
void ui_wrap(int x, int y, int w, int h, uint8_t attr, const char *text);   /* word-wrapped paragraph */
int ui_wrap_lines(const char *text, int w);    /* rows ui_wrap would use */

#endif
