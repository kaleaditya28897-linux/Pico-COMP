/* A VT100/ANSI terminal emulator (the subset that shells, editors and BBSes use), shared by the
 * serial Terminal and the Telnet/SSH client. It keeps its own screen and scrollback and draws into
 * the app area. Bytes are CP437 on screen; UTF-8 from the host is folded to CP437 or '?'. */
#ifndef COMP_VT_H
#define COMP_VT_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define VT_COLS 80
#define VT_ROWS 28
#define VT_SCROLLBACK 200

typedef struct {
    uint8_t ch, attr;
} vt_cell_t;

typedef struct {
    vt_cell_t screen[VT_ROWS][VT_COLS];
    vt_cell_t back[VT_SCROLLBACK][VT_COLS];   /* lines that scrolled off the top */
    int back_head, back_n;
    int rows, cols;
    int cx, cy, saved_cx, saved_cy;
    int top, bottom;              /* scrolling region */
    uint8_t attr;
    bool wrap_pending, origin, insert, app_cursor, autowrap, cursor_on;
    bool cp437;                   /* the host speaks CP437 (old BBSes): no UTF-8 either way */
    /* parser */
    int state;
    int params[16], nparams;
    bool priv;
    uint8_t utf8_acc, utf8_need;
    uint32_t utf8_cp;
    /* replies to the host (cursor position reports) */
    char reply[32];
    int reply_len;
} vt_t;

void vt_init(vt_t *t, int rows);
void vt_feed(vt_t *t, const void *data, size_t n);
void vt_draw(const vt_t *t, int x, int y, int scroll_back, bool show_cursor);
/* the bytes a key sends to the host (arrows depend on application-cursor mode); 0 = nothing */
int vt_key(const vt_t *t, int key, char *out, int n);
/* text of the screen (and scrollback) for saving or printing */
size_t vt_text(const vt_t *t, char *out, size_t n);

#endif
