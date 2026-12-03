/* Text editing engine (see tedit.h).
 *
 * Layout is computed on the fly: a visual line starts at the beginning of a hard line or after a wrap
 * point, and vl_next() finds where the next one starts (word wrap at the last space that fits, tabs to
 * multiples of 4). Without wrap a visual line is a hard line and the view scrolls sideways.
 */
#include <ctype.h>
#include <string.h>

#include "comp/keys.h"
#include "comp/services.h"
#include "comp/mem.h"
#include "comp/tedit.h"
#include "comp/vfs.h"
#include "comp/term.h"

#define TAB 4

/* ---------------- gap buffer ---------------- */

size_t te_len(const tedit_t *t) { return t->cap - (t->gap_end - t->gap); }

char te_at(const tedit_t *t, size_t i)
{
    return i < t->gap ? t->buf[i] : t->buf[i + (t->gap_end - t->gap)];
}

static void move_gap(tedit_t *t, size_t pos)
{
    if (pos < t->gap) {
        size_t n = t->gap - pos;
        memmove(t->buf + t->gap_end - n, t->buf + pos, n);
        t->gap -= n;
        t->gap_end -= n;
    } else if (pos > t->gap) {
        size_t n = pos - t->gap;
        memmove(t->buf + t->gap, t->buf + t->gap_end, n);
        t->gap += n;
        t->gap_end += n;
    }
}

size_t te_copy(const tedit_t *t, size_t start, size_t n, char *out)
{
    size_t len = te_len(t);
    if (start > len)
        return 0;
    if (start + n > len)
        n = len - start;
    for (size_t i = 0; i < n; i++)
        out[i] = te_at(t, start + i);
    return n;
}

const char *te_text(tedit_t *t)
{
    move_gap(t, te_len(t));
    t->buf[t->gap] = 0;               /* the gap always has at least one byte (see raw_insert) */
    return t->buf;
}

void te_init(tedit_t *t, char *mem, size_t cap)
{
    memset(t, 0, sizeof *t);
    t->buf = mem;
    t->cap = cap;
    t->gap = 0;
    t->gap_end = cap;
    t->wrap = true;
}

void te_set_text(tedit_t *t, const char *text, size_t len)
{
    if (len > t->cap - 1)
        len = t->cap - 1;
    if (text != t->buf)
        memmove(t->buf, text, len);
    t->gap = len;
    t->gap_end = t->cap;
    t->cur = t->anchor = t->top = 0;
    t->selecting = false;
    t->modified = false;
    t->nops = t->op_head = 0;
    t->utext_head = 0;
    t->hscroll = 0;
}

long te_load(tedit_t *t, const char *path)
{
    long n = vfs_read_all(path, t->buf, t->cap - 1);
    if (n < 0)
        return -1;
    te_set_text(t, t->buf, (size_t)n);        /* already in place: the copy is a no-op move */
    return n;
}

/* ---------------- undo ---------------- */

static void undo_push(tedit_t *t, int kind, size_t pos, size_t len, const char *deleted)
{
    te_op_t op = {.kind = (uint8_t)kind, .group = t->group, .pos = (uint32_t)pos, .len = (uint32_t)len};
    if (kind == 2) {
        if (len > sizeof t->utext / 2) {      /* too big to keep: forget the history */
            t->nops = 0;
            return;
        }
        op.data = t->utext_head;
        for (size_t i = 0; i < len; i++)
            t->utext[(t->utext_head + i) % sizeof t->utext] = deleted[i];
        t->utext_head = (uint32_t)((t->utext_head + len) % sizeof t->utext);
    }
    t->ops[t->op_head] = op;
    t->op_head = (t->op_head + 1) % TE_UNDO;
    if (t->nops < TE_UNDO)
        t->nops++;
}

static bool raw_insert(tedit_t *t, size_t pos, const char *s, size_t n, bool record)
{
    if (n == 0)
        return true;
    if (t->gap_end - t->gap <= n)     /* keep one byte of gap for te_text's NUL */
        return false;
    move_gap(t, pos);
    memcpy(t->buf + t->gap, s, n);
    t->gap += n;
    if (record)
        undo_push(t, 1, pos, n, NULL);
    t->modified = true;
    return true;
}

static void raw_delete(tedit_t *t, size_t pos, size_t n, bool record)
{
    size_t len = te_len(t);
    if (pos >= len || n == 0)
        return;
    if (pos + n > len)
        n = len - pos;
    move_gap(t, pos);
    if (record)
        undo_push(t, 2, pos, n, t->buf + t->gap_end);
    t->gap_end += n;
    t->modified = true;
}

bool te_undo(tedit_t *t)
{
    if (!t->nops)
        return false;
    int last = (t->op_head - 1 + TE_UNDO) % TE_UNDO;
    uint8_t g = t->ops[last].group;
    while (t->nops) {
        int i = (t->op_head - 1 + TE_UNDO) % TE_UNDO;
        te_op_t op = t->ops[i];
        if (op.group != g)
            break;
        t->op_head = i;
        t->nops--;
        if (op.kind == 1) {
            raw_delete(t, op.pos, op.len, false);
            t->cur = op.pos;
        } else {
            char tmp[256];
            size_t done = 0;
            while (done < op.len) {
                size_t k = op.len - done < sizeof tmp ? op.len - done : sizeof tmp;
                for (size_t j = 0; j < k; j++)
                    tmp[j] = t->utext[(op.data + done + j) % sizeof t->utext];
                raw_insert(t, op.pos + done, tmp, k, false);
                done += k;
            }
            t->cur = op.pos + op.len;
        }
    }
    t->anchor = t->cur;
    t->selecting = false;
    t->last_was_typing = false;
    t->group++;
    return true;
}

/* ---------------- layout ---------------- */

static int char_w(char c, int col) { return c == '\t' ? TAB - col % TAB : 1; }

/* start of the visual line after the one starting at s; *shown = characters to draw */
static size_t vl_next(const tedit_t *t, size_t s, size_t *shown)
{
    size_t len = te_len(t), i = s, space = (size_t)-1;
    int col = 0, w = t->width > 4 ? t->width : 80;
    while (i < len) {
        char c = te_at(t, i);
        if (c == '\n') {
            if (shown)
                *shown = i - s;
            return i + 1;
        }
        if (t->wrap) {
            int cw = char_w(c, col);
            if (c == ' ' && col + cw > w) {      /* a space past the margin hangs: break after it */
                if (shown)
                    *shown = i - s;
                return i + 1;
            }
            if (col + cw > w) {
                if (space != (size_t)-1 && space > s) {
                    if (shown)
                        *shown = space + 1 - s;
                    return space + 1;
                }
                if (i == s)
                    i++;
                if (shown)
                    *shown = i - s;
                return i;
            }
            if (c == ' ')
                space = i;
            col += cw;
        }
        i++;
    }
    if (shown)
        *shown = len - s;
    return len + 1;                    /* past the end: no next line */
}

static size_t hard_start(const tedit_t *t, size_t pos)
{
    while (pos > 0 && te_at(t, pos - 1) != '\n')
        pos--;
    return pos;
}

static size_t vl_start(const tedit_t *t, size_t pos)
{
    size_t s = hard_start(t, pos);
    if (!t->wrap)
        return s;
    for (;;) {
        size_t n = vl_next(t, s, NULL);
        if (n > pos || n > te_len(t))
            return s;
        if (te_at(t, n - 1) == '\n')
            return s;                  /* pos is right after... cannot happen within a hard line */
        s = n;
    }
}

/* last cursor position on the visual line starting at s */
static size_t vl_last(const tedit_t *t, size_t s)
{
    size_t n = vl_next(t, s, NULL), len = te_len(t);
    if (n > len)
        return len;
    if (te_at(t, n - 1) == '\n')
        return n - 1;
    return n - 1 > s ? n - 1 : s;      /* wrapped: up to the trailing space */
}

static int col_of(const tedit_t *t, size_t s, size_t pos)
{
    int col = 0;
    for (size_t i = s; i < pos; i++)
        col += char_w(te_at(t, i), col);
    return col;
}

static size_t pos_at_col(const tedit_t *t, size_t s, int want)
{
    size_t last = vl_last(t, s), i = s;
    int col = 0;
    while (i < last) {
        int cw = char_w(te_at(t, i), col);
        if (col + cw > want)
            break;
        col += cw;
        i++;
    }
    return i;
}

static void fix_top(tedit_t *t)
{
    int h = t->height > 0 ? t->height : 20;
    size_t line = vl_start(t, t->cur);
    if (line < t->top) {
        t->top = line;
        return;
    }
    size_t s = t->top;
    for (int r = 0; r < h; r++) {
        if (s == line)
            return;
        size_t n = vl_next(t, s, NULL);
        if (n > te_len(t))
            break;
        s = n;
    }
    /* put the cursor line at the bottom */
    s = line;
    for (int r = 0; r < h - 1 && s > 0; r++)
        s = vl_start(t, s - 1);
    t->top = s;
}

/* ---------------- editing ---------------- */

bool te_has_selection(const tedit_t *t) { return t->anchor != t->cur; }

void te_selection(const tedit_t *t, size_t *start, size_t *end)
{
    *start = t->anchor < t->cur ? t->anchor : t->cur;
    *end = t->anchor < t->cur ? t->cur : t->anchor;
}

void te_select_all(tedit_t *t)
{
    t->anchor = 0;
    t->cur = te_len(t);
    t->selecting = true;
}

static void delete_selection(tedit_t *t)
{
    size_t a, b;
    te_selection(t, &a, &b);
    raw_delete(t, a, b - a, true);
    t->cur = t->anchor = a;
    t->selecting = false;
}

bool te_insert(tedit_t *t, const char *s, size_t n)
{
    if (t->readonly)
        return false;
    if (te_has_selection(t))
        delete_selection(t);
    if (!raw_insert(t, t->cur, s, n, true))
        return false;
    t->cur += n;
    t->anchor = t->cur;
    return true;
}

void te_delete(tedit_t *t, size_t pos, size_t n)
{
    raw_delete(t, pos, n, true);
    if (t->cur > pos)
        t->cur = t->cur >= pos + n ? t->cur - n : pos;
    t->anchor = t->cur;
}

void te_goto(tedit_t *t, size_t pos)
{
    size_t len = te_len(t);
    t->cur = t->anchor = pos > len ? len : pos;
    t->selecting = false;
    t->want_col = col_of(t, vl_start(t, t->cur), t->cur);
}

void te_goto_line(tedit_t *t, int line)
{
    size_t len = te_len(t), i = 0;
    for (int l = 1; l < line && i < len; i++)
        if (te_at(t, i) == '\n')
            l++;
    te_goto(t, i);
}

void te_line_col(const tedit_t *t, int *line, int *col)
{
    int l = 1;
    for (size_t i = 0; i < t->cur; i++)
        if (te_at(t, i) == '\n')
            l++;
    *line = l;
    *col = col_of(t, hard_start(t, t->cur), t->cur) + 1;
}

int te_words(const tedit_t *t)
{
    int n = 0;
    bool in = false;
    size_t len = te_len(t);
    for (size_t i = 0; i < len; i++) {
        bool w = !isspace((unsigned char)te_at(t, i));
        if (w && !in)
            n++;
        in = w;
    }
    return n;
}

int te_lines(const tedit_t *t)
{
    int n = 1;
    size_t len = te_len(t);
    for (size_t i = 0; i < len; i++)
        n += te_at(t, i) == '\n';
    return n;
}

bool te_find(tedit_t *t, const char *needle, bool from_start)
{
    size_t n = strlen(needle), len = te_len(t);
    if (!n)
        return false;
    size_t a, b;
    te_selection(t, &a, &b);
    size_t start = from_start ? 0 : (te_has_selection(t) ? a + 1 : t->cur);
    for (int pass = 0; pass < 2; pass++) {
        for (size_t i = start; i + n <= len; i++) {
            size_t k = 0;
            while (k < n && tolower((unsigned char)te_at(t, i + k)) == tolower((unsigned char)needle[k]))
                k++;
            if (k == n) {
                t->anchor = i;
                t->cur = i + n;
                t->selecting = false;
                return true;
            }
        }
        start = 0;                     /* wrap around once */
    }
    return false;
}

int te_replace_all(tedit_t *t, const char *needle, const char *with)
{
    size_t n = strlen(needle), m = strlen(with);
    if (!n || t->readonly)
        return 0;
    int count = 0;
    t->group++;
    size_t i = 0;
    while (i + n <= te_len(t)) {
        size_t k = 0;
        while (k < n && tolower((unsigned char)te_at(t, i + k)) == tolower((unsigned char)needle[k]))
            k++;
        if (k == n) {
            raw_delete(t, i, n, true);
            if (!raw_insert(t, i, with, m, true))
                break;
            i += m;
            count++;
        } else
            i++;
    }
    t->cur = t->anchor = t->cur > te_len(t) ? te_len(t) : t->cur;
    t->group++;
    return count;
}

static bool is_word(char c) { return isalnum((unsigned char)c) || c == '_'; }

static size_t word_left(const tedit_t *t, size_t p)
{
    while (p > 0 && !is_word(te_at(t, p - 1)))
        p--;
    while (p > 0 && is_word(te_at(t, p - 1)))
        p--;
    return p;
}

static size_t word_right(const tedit_t *t, size_t p)
{
    size_t len = te_len(t);
    while (p < len && is_word(te_at(t, p)))
        p++;
    while (p < len && !is_word(te_at(t, p)))
        p++;
    return p;
}

static void move(tedit_t *t, size_t pos, bool extend, bool keep_col)
{
    if (!extend && te_has_selection(t))
        t->anchor = pos;
    t->cur = pos;
    if (!extend)
        t->anchor = pos;
    if (!keep_col)
        t->want_col = col_of(t, vl_start(t, t->cur), t->cur);
    t->last_was_typing = false;
}

bool te_key(tedit_t *t, int key)
{
    bool shift = key & KEY_SHIFT, ctrl = key & KEY_CTRL;
    int k = KEY_BASE(key);
    size_t len = te_len(t);
    if (k >= KEY_UP && k <= KEY_PGDN) {
        size_t line = vl_start(t, t->cur), p = t->cur;
        int h = t->height > 1 ? t->height - 1 : 1;
        switch (k) {
        case KEY_LEFT:
            if (!shift && te_has_selection(t)) {
                size_t a, b;
                te_selection(t, &a, &b);
                move(t, a, false, false);
                return true;
            }
            p = ctrl ? word_left(t, p) : (p > 0 ? p - 1 : 0);
            move(t, p, shift, false);
            return true;
        case KEY_RIGHT:
            if (!shift && te_has_selection(t)) {
                size_t a, b;
                te_selection(t, &a, &b);
                move(t, b, false, false);
                return true;
            }
            p = ctrl ? word_right(t, p) : (p < len ? p + 1 : len);
            move(t, p, shift, false);
            return true;
        case KEY_HOME:
            move(t, ctrl ? 0 : line, shift, false);
            return true;
        case KEY_END:
            move(t, ctrl ? len : vl_last(t, line), shift, false);
            return true;
        case KEY_UP:
        case KEY_PGUP:
            for (int i = 0; i < (k == KEY_UP ? 1 : h) && line > 0; i++)
                line = vl_start(t, line - 1);
            if (k == KEY_UP && vl_start(t, t->cur) == 0)
                p = 0;
            else
                p = pos_at_col(t, line, t->want_col);
            move(t, p, shift, true);
            return true;
        case KEY_DOWN:
        case KEY_PGDN: {
            bool moved = false;
            for (int i = 0; i < (k == KEY_DOWN ? 1 : h); i++) {
                size_t n = vl_next(t, line, NULL);
                if (n > len)
                    break;
                line = n;
                moved = true;
            }
            p = moved ? pos_at_col(t, line, t->want_col) : len;
            move(t, p, shift, true);
            return true;
        }
        }
    }
    if (key == KEY_CTRL_('a')) {
        te_select_all(t);
        return true;
    }
    if (key == KEY_CTRL_('c') || key == KEY_CTRL_('x')) {
        if (!te_has_selection(t))
            return true;
        size_t a, b;
        te_selection(t, &a, &b);
        size_t cap;
        char *tmp = scratch(&cap);
        size_t n = te_copy(t, a, b - a < cap ? b - a : cap, tmp);
        clip_set(tmp, n);
        if (key == KEY_CTRL_('x') && !t->readonly) {
            t->group++;
            delete_selection(t);
            t->group++;
        }
        return true;
    }
    if (key == KEY_INSERT) {
        t->overwrite = !t->overwrite;
        return true;
    }
    if (t->readonly)
        return false;
    if (key == KEY_CTRL_('v')) {
        size_t n;
        const char *c = clip_get(&n);
        t->group++;
        te_insert(t, c, n);
        t->group++;
        t->want_col = col_of(t, vl_start(t, t->cur), t->cur);
        return true;
    }
    if (key == KEY_CTRL_('z')) {
        te_undo(t);
        return true;
    }
    if (key == KEY_CTRL_('k')) {                       /* cut to the end of the line */
        size_t end = t->cur;
        while (end < len && te_at(t, end) != '\n')
            end++;
        if (end == t->cur && end < len)
            end++;
        static char tmp[1024];
        size_t n = te_copy(t, t->cur, end - t->cur < sizeof tmp ? end - t->cur : sizeof tmp, tmp);
        clip_set(tmp, n);
        t->group++;
        te_delete(t, t->cur, end - t->cur);
        t->group++;
        return true;
    }
    bool typing = KEY_IS_CHAR(key) || key == KEY_TAB;
    if (!typing || !t->last_was_typing)
        t->group++;
    t->last_was_typing = typing;
    if (key == KEY_BACKSPACE) {
        if (te_has_selection(t))
            delete_selection(t);
        else if (t->cur > 0) {
            raw_delete(t, t->cur - 1, 1, true);
            t->cur--;
            t->anchor = t->cur;
        }
    } else if (key == KEY_DELETE) {
        if (te_has_selection(t))
            delete_selection(t);
        else
            raw_delete(t, t->cur, 1, true);
    } else if (key == KEY_ENTER) {
        /* keep the indentation of the current line */
        char ind[64];
        int n = 0;
        size_t s = hard_start(t, t->cur);
        while (n < (int)sizeof ind - 1 && s + (size_t)n < t->cur &&
               (te_at(t, s + (size_t)n) == ' ' || te_at(t, s + (size_t)n) == '\t')) {
            ind[n] = te_at(t, s + (size_t)n);
            n++;
        }
        te_insert(t, "\n", 1);
        te_insert(t, ind, (size_t)n);
    } else if (typing) {
        char c = key == KEY_TAB ? '\t' : (char)key;
        if (t->overwrite && !te_has_selection(t) && t->cur < len && te_at(t, t->cur) != '\n')
            raw_delete(t, t->cur, 1, true);
        te_insert(t, &c, 1);
    } else
        return false;
    t->want_col = col_of(t, vl_start(t, t->cur), t->cur);
    return true;
}

/* ---------------- drawing ---------------- */

void te_draw(tedit_t *t, int x, int y, int w, int h, bool focus)
{
    if (t->width != w) {
        t->width = w;
        t->top = vl_start(t, t->top < te_len(t) ? t->top : te_len(t));
    }
    t->height = h;
    fix_top(t);
    size_t a, b;
    te_selection(t, &a, &b);
    size_t len = te_len(t), s = t->top;
    int ccol = -1, crow = -1;
    if (!t->wrap) {                    /* sideways scrolling keeps the cursor column on screen */
        int col = col_of(t, hard_start(t, t->cur), t->cur);
        if (col < t->hscroll)
            t->hscroll = col;
        if (col >= t->hscroll + w)
            t->hscroll = col - w + 1;
    }
    for (int r = 0; r < h; r++) {
        term_fill(x, y + r, w, 1, ' ', A_NORMAL);
        if (s > len)
            continue;
        size_t shown, next = vl_next(t, s, &shown);
        int col = 0;
        for (size_t i = s; i <= s + shown; i++) {
            if (i == t->cur) {
                ccol = col - (t->wrap ? 0 : t->hscroll);
                crow = r;
            }
            if (i == s + shown)
                break;
            char c = te_at(t, i);
            int cw = char_w(c, col);
            uint8_t attr = (i >= a && i < b) ? A_SELECT : A_NORMAL;
            for (int k = 0; k < cw; k++) {
                int sx = col + k - (t->wrap ? 0 : t->hscroll);
                if (sx >= 0 && sx < w)
                    term_put(x + sx, y + r, c == '\t' ? ' ' : (uint8_t)c, attr);
            }
            col += cw;
        }
        if (!t->wrap && t->hscroll > 0)
            term_put(x, y + r, 0x11, A_DIM);
        s = next;
    }
    if (focus && crow >= 0 && ccol >= 0 && ccol < w)
        term_cursor(x + ccol, y + crow);
    else if (focus)
        term_cursor(-1, -1);
}
