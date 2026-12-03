/* Character-cell screen shared by all apps.
 *
 * The screen is TERM_COLS x term_rows() cells (80 x 30 at 640x480, 80 x 25 at 720x400). Each cell is a
 * CP437 character plus an attribute byte: low nibble = foreground intensity, high nibble = background
 * intensity, both indexes into the active colour scheme's 16-step ramp (amber, green or paper). The
 * device backend renders straight from this buffer (no frame buffer); the host simulator maps the
 * intensities to ANSI colours.
 *
 * Row 0 is the system status bar and the last row the hotkey bar; apps draw in between
 * (term_app_top() .. term_app_bottom()).
 */
#ifndef COMP_TERM_H
#define COMP_TERM_H

#include <stdarg.h>
#include <stdint.h>

#define TERM_COLS 80
#define TERM_MAX_ROWS 30

#define ATTR(fg, bg) ((uint8_t)(((bg) << 4) | (fg)))
#define A_NORMAL  ATTR(11, 0)
#define A_BRIGHT  ATTR(15, 0)
#define A_DIM     ATTR(6, 0)
#define A_FAINT   ATTR(4, 0)
#define A_INVERSE ATTR(0, 11)
#define A_SELECT  ATTR(0, 15)
#define A_BAR     ATTR(0, 9)       /* status and hotkey bars */
#define A_BARKEY  ATTR(15, 4)      /* the key names in the hotkey bar */
#define A_TITLE   ATTR(15, 3)

typedef struct {
    uint8_t ch;
    uint8_t attr;
} cell_t;

void term_init(int rows);
int term_rows(void);
static inline int term_cols(void) { return TERM_COLS; }
static inline int term_app_top(void) { return 1; }
int term_app_bottom(void);                     /* last row apps may use (rows - 2) */
static inline int term_app_rows(void) { return term_app_bottom() - term_app_top() + 1; }

void term_clear(uint8_t attr);
void term_clear_app(uint8_t attr);             /* rows top..bottom only */
void term_put(int x, int y, uint8_t ch, uint8_t attr);
int term_puts(int x, int y, uint8_t attr, const char *s);           /* clipped; returns columns written */
int term_putsn(int x, int y, uint8_t attr, const char *s, int max); /* at most max columns */
int term_printf(int x, int y, uint8_t attr, const char *fmt, ...) __attribute__((format(printf, 4, 5)));
void term_fill(int x, int y, int w, int h, uint8_t ch, uint8_t attr);
void term_attr(int x, int y, int w, uint8_t attr);                  /* recolour a run of cells */
void term_box(int x, int y, int w, int h, uint8_t attr, const char *title);
void term_hline(int x, int y, int w, uint8_t attr);
void term_scroll_up(int top, int bottom, uint8_t attr);
void term_cursor(int x, int y);                /* text cursor; (-1, -1) hides it */
void term_cursor_get(int *x, int *y);
cell_t *term_cells(void);                      /* rows * TERM_COLS cells, for the display backend */
cell_t term_cell(int x, int y);
void term_row_text(int y, char *out, int n);   /* a row as plain text (tests, printing, screenshots) */

/* change tracking for backends that redraw incrementally (the host terminal) */
int term_dirty(void);
void term_clean(void);

#endif
