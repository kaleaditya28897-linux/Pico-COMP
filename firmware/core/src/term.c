/* Character-cell screen (see term.h). */
#include <stdio.h>
#include <string.h>

#include "comp/term.h"

static cell_t cells[TERM_MAX_ROWS * TERM_COLS];
static int rows = TERM_MAX_ROWS;
static int cur_x = -1, cur_y = -1;
static int dirty = 1;

void term_init(int r)
{
    rows = r < 3 ? 3 : r > TERM_MAX_ROWS ? TERM_MAX_ROWS : r;
    term_clear(A_NORMAL);
}

int term_rows(void) { return rows; }
int term_app_bottom(void) { return rows - 2; }
cell_t *term_cells(void) { return cells; }
int term_dirty(void) { return dirty; }
void term_clean(void) { dirty = 0; }

cell_t term_cell(int x, int y)
{
    if (x < 0 || y < 0 || x >= TERM_COLS || y >= rows)
        return (cell_t){' ', A_NORMAL};
    return cells[y * TERM_COLS + x];
}

void term_put(int x, int y, uint8_t ch, uint8_t attr)
{
    if (x < 0 || y < 0 || x >= TERM_COLS || y >= rows)
        return;
    cell_t *c = &cells[y * TERM_COLS + x];
    if (c->ch != ch || c->attr != attr) {
        c->ch = ch;
        c->attr = attr;
        dirty = 1;
    }
}

void term_fill(int x, int y, int w, int h, uint8_t ch, uint8_t attr)
{
    for (int j = 0; j < h; j++)
        for (int i = 0; i < w; i++)
            term_put(x + i, y + j, ch, attr);
}

void term_clear(uint8_t attr) { term_fill(0, 0, TERM_COLS, rows, ' ', attr); }

void term_clear_app(uint8_t attr)
{
    term_fill(0, term_app_top(), TERM_COLS, term_app_rows(), ' ', attr);
}

int term_putsn(int x, int y, uint8_t attr, const char *s, int max)
{
    int n = 0;
    while (*s && n < max) {
        unsigned char ch = (unsigned char)*s++;
        if (ch == '\t')
            ch = ' ';
        term_put(x + n, y, ch, attr);
        n++;
    }
    return n;
}

int term_puts(int x, int y, uint8_t attr, const char *s) { return term_putsn(x, y, attr, s, TERM_COLS - x); }

int term_printf(int x, int y, uint8_t attr, const char *fmt, ...)
{
    char buf[TERM_COLS * 2 + 1];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(buf, sizeof buf, fmt, ap);
    va_end(ap);
    return term_puts(x, y, attr, buf);
}

void term_attr(int x, int y, int w, uint8_t attr)
{
    for (int i = 0; i < w; i++) {
        cell_t c = term_cell(x + i, y);
        term_put(x + i, y, c.ch, attr);
    }
}

void term_hline(int x, int y, int w, uint8_t attr) { term_fill(x, y, w, 1, 0xC4, attr); }

void term_box(int x, int y, int w, int h, uint8_t attr, const char *title)
{
    /* CP437 single-line box */
    term_put(x, y, 0xDA, attr);
    term_put(x + w - 1, y, 0xBF, attr);
    term_put(x, y + h - 1, 0xC0, attr);
    term_put(x + w - 1, y + h - 1, 0xD9, attr);
    term_fill(x + 1, y, w - 2, 1, 0xC4, attr);
    term_fill(x + 1, y + h - 1, w - 2, 1, 0xC4, attr);
    term_fill(x, y + 1, 1, h - 2, 0xB3, attr);
    term_fill(x + w - 1, y + 1, 1, h - 2, 0xB3, attr);
    term_fill(x + 1, y + 1, w - 2, h - 2, ' ', attr);
    if (title && *title) {
        int tw = (int)strlen(title) + 2;
        if (tw > w - 4)
            tw = w - 4;
        int tx = x + (w - tw) / 2;
        term_put(tx, y, ' ', attr);
        term_putsn(tx + 1, y, attr, title, tw - 2);
        term_put(tx + tw - 1, y, ' ', attr);
    }
}

void term_scroll_up(int top, int bottom, uint8_t attr)
{
    if (top < 0 || bottom >= rows || top >= bottom)
        return;
    memmove(&cells[top * TERM_COLS], &cells[(top + 1) * TERM_COLS], (size_t)(bottom - top) * TERM_COLS * sizeof(cell_t));
    for (int i = 0; i < TERM_COLS; i++)
        cells[bottom * TERM_COLS + i] = (cell_t){' ', attr};
    dirty = 1;
}

void term_cursor(int x, int y)
{
    if (x != cur_x || y != cur_y)
        dirty = 1;
    cur_x = x;
    cur_y = y;
}

void term_cursor_get(int *x, int *y)
{
    *x = cur_x;
    *y = cur_y;
}

void term_row_text(int y, char *out, int n)
{
    int i = 0;
    for (; i < TERM_COLS && i < n - 1; i++)
        out[i] = (char)term_cell(i, y).ch;
    out[i] = 0;
    while (i > 0 && out[i - 1] == ' ')
        out[--i] = 0;
}
