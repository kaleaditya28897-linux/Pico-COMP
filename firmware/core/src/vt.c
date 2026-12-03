/* VT100/ANSI terminal emulator (see vt.h). */
#include <stdio.h>
#include <string.h>

#include "comp/keys.h"
#include "comp/term.h"
#include "comp/util.h"
#include "comp/vt.h"

enum { S_GROUND, S_ESC, S_CSI, S_OSC, S_CHARSET };

void vt_init(vt_t *t, int rows)
{
    memset(t, 0, sizeof *t);
    t->rows = rows > VT_ROWS ? VT_ROWS : rows;
    t->cols = VT_COLS;
    t->bottom = t->rows - 1;
    t->attr = A_NORMAL;
    t->autowrap = true;
    t->cursor_on = true;
    for (int y = 0; y < VT_ROWS; y++)
        for (int x = 0; x < VT_COLS; x++)
            t->screen[y][x] = (vt_cell_t){' ', A_NORMAL};
}

static void clear_cells(vt_t *t, int y, int x0, int x1)
{
    for (int x = x0; x < x1 && x < t->cols; x++)
        t->screen[y][x] = (vt_cell_t){' ', A_NORMAL};
}

static void scroll_up(vt_t *t, int top, int bottom, int n)
{
    for (int k = 0; k < n; k++) {
        if (top == 0) {              /* the line leaving the full screen goes to scrollback */
            int slot = (t->back_head + t->back_n) % VT_SCROLLBACK;
            memcpy(t->back[slot], t->screen[0], sizeof t->back[0]);
            if (t->back_n < VT_SCROLLBACK)
                t->back_n++;
            else
                t->back_head = (t->back_head + 1) % VT_SCROLLBACK;
        }
        memmove(t->screen[top], t->screen[top + 1], sizeof t->screen[0] * (size_t)(bottom - top));
        clear_cells(t, bottom, 0, t->cols);
    }
}

static void scroll_down(vt_t *t, int top, int bottom, int n)
{
    for (int k = 0; k < n; k++) {
        memmove(t->screen[top + 1], t->screen[top], sizeof t->screen[0] * (size_t)(bottom - top));
        clear_cells(t, top, 0, t->cols);
    }
}

static void newline(vt_t *t)
{
    if (t->cy == t->bottom)
        scroll_up(t, t->top, t->bottom, 1);
    else if (t->cy < t->rows - 1)
        t->cy++;
}

/* CP437 128..255 as Unicode */
const uint16_t cp437_unicode[128] = {
    0x00C7, 0x00FC, 0x00E9, 0x00E2, 0x00E4, 0x00E0, 0x00E5, 0x00E7, 0x00EA, 0x00EB, 0x00E8, 0x00EF,
    0x00EE, 0x00EC, 0x00C4, 0x00C5, 0x00C9, 0x00E6, 0x00C6, 0x00F4, 0x00F6, 0x00F2, 0x00FB, 0x00F9,
    0x00FF, 0x00D6, 0x00DC, 0x00A2, 0x00A3, 0x00A5, 0x20A7, 0x0192, 0x00E1, 0x00ED, 0x00F3, 0x00FA,
    0x00F1, 0x00D1, 0x00AA, 0x00BA, 0x00BF, 0x2310, 0x00AC, 0x00BD, 0x00BC, 0x00A1, 0x00AB, 0x00BB,
    0x2591, 0x2592, 0x2593, 0x2502, 0x2524, 0x2561, 0x2562, 0x2556, 0x2555, 0x2563, 0x2551, 0x2557,
    0x255D, 0x255C, 0x255B, 0x2510, 0x2514, 0x2534, 0x252C, 0x251C, 0x2500, 0x253C, 0x255E, 0x255F,
    0x255A, 0x2554, 0x2569, 0x2566, 0x2560, 0x2550, 0x256C, 0x2567, 0x2568, 0x2564, 0x2565, 0x2559,
    0x2558, 0x2552, 0x2553, 0x256B, 0x256A, 0x2518, 0x250C, 0x2588, 0x2584, 0x258C, 0x2590, 0x2580,
    0x03B1, 0x00DF, 0x0393, 0x03C0, 0x03A3, 0x03C3, 0x00B5, 0x03C4, 0x03A6, 0x0398, 0x03A9, 0x03B4,
    0x221E, 0x03C6, 0x03B5, 0x2229, 0x2261, 0x00B1, 0x2265, 0x2264, 0x2320, 0x2321, 0x00F7, 0x2248,
    0x00B0, 0x2219, 0x00B7, 0x221A, 0x207F, 0x00B2, 0x25A0, 0x00A0,
};

/* Unicode code point to CP437 (the common ones; others become '?') */
uint8_t cp437_from_unicode(uint32_t cp)
{
    static const struct {
        uint16_t u;
        uint8_t c;
    } map[] = {
        {0x00C7, 128}, {0x00FC, 129}, {0x00E9, 130}, {0x00E2, 131}, {0x00E4, 132}, {0x00E0, 133}, {0x00E5, 134},
        {0x00E7, 135}, {0x00EA, 136}, {0x00EB, 137}, {0x00E8, 138}, {0x00EF, 139}, {0x00EE, 140}, {0x00EC, 141},
        {0x00C4, 142}, {0x00C5, 143}, {0x00C9, 144}, {0x00E6, 145}, {0x00C6, 146}, {0x00F4, 147}, {0x00F6, 148},
        {0x00F2, 149}, {0x00FB, 150}, {0x00F9, 151}, {0x00FF, 152}, {0x00D6, 153}, {0x00DC, 154}, {0x00A2, 155},
        {0x00A3, 156}, {0x00A5, 157}, {0x00E1, 160}, {0x00ED, 161}, {0x00F3, 162}, {0x00FA, 163}, {0x00F1, 164},
        {0x00D1, 165}, {0x00BF, 168}, {0x00BD, 171}, {0x00BC, 172}, {0x00A1, 173}, {0x00AB, 174}, {0x00BB, 175},
        {0x2591, 176}, {0x2592, 177}, {0x2593, 178}, {0x2502, 179}, {0x2524, 180}, {0x2510, 191}, {0x2514, 192},
        {0x2534, 193}, {0x252C, 194}, {0x251C, 195}, {0x2500, 196}, {0x253C, 197}, {0x2550, 205}, {0x2551, 186},
        {0x2554, 201}, {0x2557, 187}, {0x255A, 200}, {0x255D, 188}, {0x2518, 217}, {0x250C, 218}, {0x2588, 219},
        {0x2584, 220}, {0x258C, 221}, {0x2590, 222}, {0x2580, 223}, {0x00DF, 225}, {0x03C0, 227}, {0x00B5, 230},
        {0x00B1, 241}, {0x00F7, 246}, {0x00B0, 248}, {0x2022, 249}, {0x00B7, 250}, {0x00B2, 253}, {0x25A0, 254},
        {0x00A0, 255}, {0x2018, '\''}, {0x2019, '\''}, {0x201C, '"'}, {0x201D, '"'}, {0x2013, '-'}, {0x2014, '-'},
        {0x2026, '.'}, {0x20AC, 'E'},
    };
    if (cp < 128)
        return (uint8_t)cp;
    for (int i = 0; i < 128; i++)
        if (cp437_unicode[i] == cp)
            return (uint8_t)(128 + i);
    for (size_t i = 0; i < sizeof map / sizeof map[0]; i++)
        if (map[i].u == cp)
            return map[i].c;
    return '?';
}

size_t utf8_fold(char *buf, size_t len)
{
    size_t o = 0, i = 0;
    while (i < len) {
        uint8_t c = (uint8_t)buf[i];
        if (c < 0xC0) {                         /* ASCII, or a stray continuation byte */
            buf[o++] = c < 0x80 ? (char)c : '?';
            i++;
            continue;
        }
        size_t need = c >= 0xF0 ? 3 : c >= 0xE0 ? 2 : 1;
        uint32_t cp = c & (0x3Fu >> need);
        size_t k = 1;
        while (k <= need && i + k < len && ((uint8_t)buf[i + k] & 0xC0) == 0x80) {
            cp = cp << 6 | ((uint8_t)buf[i + k] & 0x3F);
            k++;
        }
        buf[o++] = k > need ? (char)cp437_from_unicode(cp) : '?';
        i += k;
    }
    return o;
}

static void put(vt_t *t, uint8_t c)
{
    if (t->wrap_pending) {
        t->wrap_pending = false;
        t->cx = 0;
        newline(t);
    }
    if (t->insert)
        memmove(&t->screen[t->cy][t->cx + 1], &t->screen[t->cy][t->cx],
                sizeof(vt_cell_t) * (size_t)(t->cols - t->cx - 1));
    t->screen[t->cy][t->cx] = (vt_cell_t){c, t->attr};
    if (t->cx == t->cols - 1) {
        if (t->autowrap)
            t->wrap_pending = true;
    } else
        t->cx++;
}

static int param(const vt_t *t, int i, int def)
{
    return i < t->nparams && t->params[i] > 0 ? t->params[i] : def;
}

static void clamp(vt_t *t)
{
    if (t->cx < 0) t->cx = 0;
    if (t->cx >= t->cols) t->cx = t->cols - 1;
    if (t->cy < 0) t->cy = 0;
    if (t->cy >= t->rows) t->cy = t->rows - 1;
    t->wrap_pending = false;
}

static void reply(vt_t *t, const char *s)
{
    int n = (int)strlen(s);
    if (t->reply_len + n < (int)sizeof t->reply) {
        memcpy(t->reply + t->reply_len, s, (size_t)n);
        t->reply_len += n;
    }
}

static void sgr(vt_t *t)
{
    if (!t->nparams) {
        t->attr = A_NORMAL;
        return;
    }
    for (int i = 0; i < t->nparams; i++) {
        int p = t->params[i];
        if (p == 0 || p == 22 || p == 27 || p == 39)
            t->attr = A_NORMAL;
        else if (p == 1)
            t->attr = A_BRIGHT;
        else if (p == 2)
            t->attr = A_DIM;
        else if (p == 7)
            t->attr = A_INVERSE;
        else if (p >= 30 && p <= 37)
            /* colours become brightness on a one-colour screen: dark colours dimmer */
            t->attr = (p == 30 || p == 34) ? A_DIM : t->attr == A_INVERSE ? A_INVERSE : A_NORMAL;
        else if (p >= 90 && p <= 97)
            t->attr = A_BRIGHT;
        else if (p >= 40 && p <= 47 && p != 40)
            t->attr = A_INVERSE;
        else if (p == 38 || p == 48) {           /* 256-colour / true colour: skip the arguments */
            i += i + 1 < t->nparams && t->params[i + 1] == 5 ? 2 : 4;
        }
    }
}

static void csi(vt_t *t, uint8_t c)
{
    int n = param(t, 0, 1);
    switch (c) {
    case 'A': t->cy -= n; if (t->cy < t->top && t->cy + n >= t->top) t->cy = t->top; clamp(t); break;
    case 'B': t->cy += n; if (t->cy > t->bottom && t->cy - n <= t->bottom) t->cy = t->bottom; clamp(t); break;
    case 'C': t->cx += n; clamp(t); break;
    case 'D': t->cx -= n; clamp(t); break;
    case 'E': t->cx = 0; t->cy += n; clamp(t); break;
    case 'F': t->cx = 0; t->cy -= n; clamp(t); break;
    case 'G': case '`': t->cx = n - 1; clamp(t); break;
    case 'd': t->cy = n - 1; clamp(t); break;
    case 'H': case 'f':
        t->cy = param(t, 0, 1) - 1 + (t->origin ? t->top : 0);
        t->cx = param(t, 1, 1) - 1;
        clamp(t);
        break;
    case 'J': {
        int m = t->nparams ? t->params[0] : 0;
        if (m == 0) {
            clear_cells(t, t->cy, t->cx, t->cols);
            for (int y = t->cy + 1; y < t->rows; y++)
                clear_cells(t, y, 0, t->cols);
        } else if (m == 1) {
            clear_cells(t, t->cy, 0, t->cx + 1);
            for (int y = 0; y < t->cy; y++)
                clear_cells(t, y, 0, t->cols);
        } else
            for (int y = 0; y < t->rows; y++)
                clear_cells(t, y, 0, t->cols);
        break;
    }
    case 'K': {
        int m = t->nparams ? t->params[0] : 0;
        if (m == 0) clear_cells(t, t->cy, t->cx, t->cols);
        else if (m == 1) clear_cells(t, t->cy, 0, t->cx + 1);
        else clear_cells(t, t->cy, 0, t->cols);
        break;
    }
    case 'L': if (t->cy >= t->top && t->cy <= t->bottom) scroll_down(t, t->cy, t->bottom, n); break;
    case 'M': if (t->cy >= t->top && t->cy <= t->bottom) scroll_up(t, t->cy, t->bottom, n); break;
    case 'P':
        for (int k = 0; k < n; k++) {
            memmove(&t->screen[t->cy][t->cx], &t->screen[t->cy][t->cx + 1],
                    sizeof(vt_cell_t) * (size_t)(t->cols - t->cx - 1));
            t->screen[t->cy][t->cols - 1] = (vt_cell_t){' ', A_NORMAL};
        }
        break;
    case '@':
        for (int k = 0; k < n; k++) {
            memmove(&t->screen[t->cy][t->cx + 1], &t->screen[t->cy][t->cx],
                    sizeof(vt_cell_t) * (size_t)(t->cols - t->cx - 1));
            t->screen[t->cy][t->cx] = (vt_cell_t){' ', A_NORMAL};
        }
        break;
    case 'X': clear_cells(t, t->cy, t->cx, t->cx + n); break;
    case 'S': scroll_up(t, t->top, t->bottom, n); break;
    case 'T': scroll_down(t, t->top, t->bottom, n); break;
    case 'm': sgr(t); break;
    case 'r':
        t->top = param(t, 0, 1) - 1;
        t->bottom = param(t, 1, t->rows) - 1;
        if (t->top < 0 || t->bottom >= t->rows || t->top >= t->bottom) {
            t->top = 0;
            t->bottom = t->rows - 1;
        }
        t->cx = 0;
        t->cy = t->origin ? t->top : 0;
        break;
    case 's': t->saved_cx = t->cx; t->saved_cy = t->cy; break;
    case 'u': t->cx = t->saved_cx; t->cy = t->saved_cy; clamp(t); break;
    case 'n':
        if (param(t, 0, 0) == 6) {
            char b[24];
            snprintf(b, sizeof b, "\x1b[%d;%dR", t->cy + 1, t->cx + 1);
            reply(t, b);
        } else if (param(t, 0, 0) == 5)
            reply(t, "\x1b[0n");
        break;
    case 'c': reply(t, "\x1b[?1;0c"); break;   /* VT100, no options */
    case 'h': case 'l': {
        bool on = c == 'h';
        for (int i = 0; i < t->nparams; i++) {
            int p = t->params[i];
            if (t->priv) {
                if (p == 1) t->app_cursor = on;
                else if (p == 6) { t->origin = on; t->cx = 0; t->cy = on ? t->top : 0; }
                else if (p == 7) t->autowrap = on;
                else if (p == 25) t->cursor_on = on;
                else if (p == 1049 || p == 47 || p == 1047) {   /* alternate screen: just clear */
                    for (int y = 0; y < t->rows; y++)
                        clear_cells(t, y, 0, t->cols);
                    if (on) { t->cx = t->cy = 0; }
                }
            } else if (p == 4)
                t->insert = on;
        }
        break;
    }
    }
}

void vt_feed(vt_t *t, const void *data, size_t n)
{
    const uint8_t *p = data;
    for (size_t i = 0; i < n; i++) {
        uint8_t c = p[i];
        /* UTF-8 sequences fold to one CP437 glyph */
        if (t->state == S_GROUND && t->utf8_need) {
            if ((c & 0xC0) == 0x80) {
                t->utf8_cp = (t->utf8_cp << 6) | (c & 0x3F);
                if (--t->utf8_need == 0)
                    put(t, cp437_from_unicode(t->utf8_cp));
                continue;
            }
            t->utf8_need = 0;
        }
        switch (t->state) {
        case S_GROUND:
            if (c == 0x1B)
                t->state = S_ESC;
            else if (c == '\r') {
                t->cx = 0;
                t->wrap_pending = false;
            } else if (c == '\n' || c == 0x0B || c == 0x0C)
                newline(t), t->wrap_pending = false;
            else if (c == '\b') {
                if (t->cx > 0)
                    t->cx--;
                t->wrap_pending = false;
            } else if (c == '\t') {
                t->cx = (t->cx / 8 + 1) * 8;
                if (t->cx >= t->cols)
                    t->cx = t->cols - 1;
            } else if (c == 0x07)
                ;                            /* bell: the app may beep */
            else if (!t->cp437 && c >= 0xC2 && c <= 0xF4) {
                t->utf8_need = c >= 0xF0 ? 3 : c >= 0xE0 ? 2 : 1;
                t->utf8_cp = c & (c >= 0xF0 ? 0x07 : c >= 0xE0 ? 0x0F : 0x1F);
            } else if (c >= 0x20 && c != 0x7F)
                put(t, c);
            break;
        case S_ESC:
            t->state = S_GROUND;
            if (c == '[') {
                t->state = S_CSI;
                t->nparams = 0;
                t->priv = false;
                memset(t->params, 0, sizeof t->params);
            } else if (c == ']')
                t->state = S_OSC;
            else if (c == '(' || c == ')')
                t->state = S_CHARSET;
            else if (c == '7') { t->saved_cx = t->cx; t->saved_cy = t->cy; }
            else if (c == '8') { t->cx = t->saved_cx; t->cy = t->saved_cy; clamp(t); }
            else if (c == 'D') newline(t);
            else if (c == 'E') { t->cx = 0; newline(t); }
            else if (c == 'M') {
                if (t->cy == t->top)
                    scroll_down(t, t->top, t->bottom, 1);
                else if (t->cy > 0)
                    t->cy--;
            } else if (c == 'c')
                vt_init(t, t->rows);
            break;
        case S_CSI:
            if (c == '?' || c == '>' || c == '=')
                t->priv = true;
            else if (c >= '0' && c <= '9') {
                if (!t->nparams)
                    t->nparams = 1;
                t->params[t->nparams - 1] = t->params[t->nparams - 1] * 10 + (c - '0');
            } else if (c == ';') {
                if (!t->nparams)
                    t->nparams = 1;
                if (t->nparams < 16)
                    t->nparams++;
            } else if (c >= 0x40 && c <= 0x7E) {
                csi(t, c);
                t->state = S_GROUND;
            } else if (c < 0x20 || c > 0x7E)
                t->state = S_GROUND;
            break;
        case S_OSC:                          /* window titles etc.: ignored until BEL or ST */
            if (c == 0x07 || c == 0x1B)
                t->state = c == 0x1B ? S_ESC : S_GROUND;
            break;
        case S_CHARSET:
            t->state = S_GROUND;
            break;
        }
    }
}

void vt_draw(const vt_t *t, int x, int y, int scroll_back, bool show_cursor)
{
    int sb = scroll_back > t->back_n ? t->back_n : scroll_back;
    for (int r = 0; r < t->rows; r++) {
        const vt_cell_t *line;
        int src = r - sb;
        if (src < 0)
            line = t->back[(t->back_head + t->back_n + src) % VT_SCROLLBACK];
        else
            line = t->screen[src];
        for (int c = 0; c < t->cols && x + c < TERM_COLS; c++)
            term_put(x + c, y + r, line[c].ch ? line[c].ch : ' ', line[c].attr);
    }
    if (show_cursor && t->cursor_on && !sb)
        term_cursor(x + t->cx, y + t->cy);
    else
        term_cursor(-1, -1);
}

int vt_key(const vt_t *t, int key, char *out, int n)
{
    const char *s = NULL;
    char b[8];
    int base = KEY_BASE(key);
    bool ctrl = key & KEY_CTRL;
    switch (base) {
    case KEY_UP: s = t->app_cursor ? "\x1bOA" : "\x1b[A"; break;
    case KEY_DOWN: s = t->app_cursor ? "\x1bOB" : "\x1b[B"; break;
    case KEY_RIGHT: s = t->app_cursor ? "\x1bOC" : "\x1b[C"; break;
    case KEY_LEFT: s = t->app_cursor ? "\x1bOD" : "\x1b[D"; break;
    case KEY_HOME: s = "\x1b[H"; break;
    case KEY_END: s = "\x1b[F"; break;
    case KEY_PGUP: s = "\x1b[5~"; break;
    case KEY_PGDN: s = "\x1b[6~"; break;
    case KEY_INSERT: s = "\x1b[2~"; break;
    case KEY_DELETE: s = "\x1b[3~"; break;
    case KEY_ENTER: s = "\r"; break;
    case KEY_BACKSPACE: s = "\x7f"; break;
    case KEY_TAB: s = key & KEY_SHIFT ? "\x1b[Z" : "\t"; break;
    case KEY_ESC: s = "\x1b"; break;
    case KEY_F1: s = "\x1bOP"; break;
    case KEY_F2: s = "\x1bOQ"; break;
    case KEY_F3: s = "\x1bOR"; break;
    case KEY_F4: s = "\x1bOS"; break;
    case KEY_F5: s = "\x1b[15~"; break;
    case KEY_F6: s = "\x1b[17~"; break;
    case KEY_F7: s = "\x1b[18~"; break;
    case KEY_F8: s = "\x1b[19~"; break;
    case KEY_F9: s = "\x1b[20~"; break;
    case KEY_F10: s = "\x1b[21~"; break;
    default:
        if (base < 0x100) {
            if (ctrl && base >= '@' && base <= '~') {
                b[0] = (char)(base & 0x1F);  /* Ctrl+C = 3 */
                b[1] = 0;
            } else if (ctrl && base == ' ') {
                b[0] = 0;
                if (n < 1)
                    return 0;
                out[0] = 0;
                return 1;
            } else {
                if (key & KEY_ALT) {         /* Alt+x = ESC x */
                    b[0] = 0x1b;
                    b[1] = (char)base;
                    b[2] = 0;
                } else if (base >= 0x80 && !t->cp437) {
                    cp437_to_utf8((const char *)&(char){(char)base}, 1, b, sizeof b);   /* a CP437 letter as UTF-8 */
                } else {
                    b[0] = (char)base;
                    b[1] = 0;
                }
            }
            s = b;
        }
    }
    if (!s)
        return 0;
    int len = (int)strlen(s);
    if (len > n)
        return 0;
    memcpy(out, s, (size_t)len);
    return len;
}

size_t vt_text(const vt_t *t, char *out, size_t n)
{
    size_t k = 0;
    for (int i = 0; i < t->back_n + t->rows && k + VT_COLS + 2 < n; i++) {
        const vt_cell_t *line = i < t->back_n ? t->back[(t->back_head + i) % VT_SCROLLBACK] : t->screen[i - t->back_n];
        int end = t->cols;
        while (end > 0 && (line[end - 1].ch == ' ' || !line[end - 1].ch))
            end--;
        for (int c = 0; c < end; c++)
            out[k++] = (char)line[c].ch;
        out[k++] = '\n';
    }
    if (k < n)
        out[k] = 0;
    return k;
}
