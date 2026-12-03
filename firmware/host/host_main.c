/* comp_sim: the Pico-COMP firmware in a Linux terminal.
 *
 *   comp_sim [--data DIR] [--rows 25|30] [--serial /dev/ttyUSB0]
 *                                             run interactively (needs a terminal >= 80 x rows)
 *   comp_sim --sticker                        print the hotkey sticker (Markdown)
 *
 * Keys: the Fn layer is Shift+F1..F12 (Fn+F-keys) and Esc Esc (Fn+Esc); PgUp/PgDn/Home/End/Ins/Del are
 * the PC's own. Ctrl+\ quits the simulator.
 */
#define _GNU_SOURCE
#include <errno.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <termios.h>
#include <unistd.h>

#include "comp/app.h"
#include "comp/hotkeys.h"
#include "comp/keys.h"
#include "comp/term.h"
#include "comp/util.h"
#include "host.h"

static struct termios saved;
static cell_t shown[TERM_MAX_ROWS * TERM_COLS];
static int shown_valid;
static int last_cx = -2, last_cy = -2;

static void restore(void)
{
    tcsetattr(0, TCSAFLUSH, &saved);
    fputs("\x1b[0m\x1b[?25h\x1b[?1049l", stdout);
    fflush(stdout);
}

static void on_signal(int s)
{
    (void)s;
    restore();
    _exit(1);
}

static void raw_mode(void)
{
    tcgetattr(0, &saved);
    struct termios t = saved;
    t.c_iflag &= ~(unsigned)(BRKINT | ICRNL | INPCK | ISTRIP | IXON);
    t.c_oflag &= ~(unsigned)OPOST;
    t.c_cflag |= CS8;
    t.c_lflag &= ~(unsigned)(ECHO | ICANON | IEXTEN | ISIG);
    t.c_cc[VMIN] = 0;
    t.c_cc[VTIME] = 0;
    tcsetattr(0, TCSAFLUSH, &t);
    atexit(restore);
    signal(SIGTERM, on_signal);
    signal(SIGINT, on_signal);
    fputs("\x1b[?1049h\x1b[2J", stdout);
}

/* CP437 -> UTF-8 for the glyphs the apps use */
static const char *cp437(uint8_t c)
{
    static char b[2];
    switch (c) {
    case 0xB3: return "│"; case 0xC4: return "─"; case 0xDA: return "┌"; case 0xBF: return "┐";
    case 0xC0: return "└"; case 0xD9: return "┘"; case 0xC3: return "├"; case 0xB4: return "┤";
    case 0xC2: return "┬"; case 0xC1: return "┴"; case 0xC5: return "┼"; case 0xCD: return "═";
    case 0xBA: return "║"; case 0xC9: return "╔"; case 0xBB: return "╗"; case 0xC8: return "╚";
    case 0xBC: return "╝"; case 0xB0: return "░"; case 0xB1: return "▒"; case 0xB2: return "▓";
    case 0xDB: return "█"; case 0xDC: return "▄"; case 0xDF: return "▀"; case 0xFE: return "■";
    case 0x18: return "↑"; case 0x19: return "↓"; case 0x1A: return "→"; case 0x1B: return "←";
    case 0x10: return "►"; case 0x11: return "◄"; case 0xF9: return "∙"; case 0xFA: return "·";
    case 0x07: return "•"; case 0x04: return "♦"; case 0x03: return "♥"; case 0x01: return "☺";
    case 0x02: return "☻"; case 0x0F: return "☼"; case 0xF8: return "°"; case 0xFB: return "√";
    case 0xE3: return "π"; case 0xF1: return "±"; case 0xF6: return "÷"; case 0x9C: return "£";
    case 0xAE: return "«"; case 0xAF: return "»"; case 0x0E: return "♫"; case 0x05: return "♣";
    case 0x06: return "♠";
    }
    if (c < 32 || c >= 127) {
        b[0] = '?';
        b[1] = 0;
        return b;
    }
    b[0] = (char)c;
    b[1] = 0;
    return b;
}

static void rgb(int i, int *r, int *g, int *b)
{
    int base[3][3] = {{255, 176, 0}, {51, 255, 51}, {0, 0, 0}};
    scheme_t s = host_scheme();
    if (s == SCHEME_PAPER) {              /* dark ink on light paper: intensity 15 = black */
        int v = 240 - 225 * i / 15;
        *r = v;
        *g = v;
        *b = v - (i == 0 ? 8 : 0);
        return;
    }
    *r = base[s][0] * i / 15;
    *g = base[s][1] * i / 15;
    *b = base[s][2] * i / 15;
}

static void render(void)
{
    if (!host_display_on()) {
        if (shown_valid) {
            fputs("\x1b[0m\x1b[2J\x1b[?25l", stdout);
            fflush(stdout);
            shown_valid = 0;
        }
        return;
    }
    int cx, cy;
    term_cursor_get(&cx, &cy);
    if (!term_dirty() && shown_valid && cx == last_cx && cy == last_cy)
        return;
    static scheme_t last_scheme = (scheme_t)-1;
    if (host_scheme() != last_scheme) {
        shown_valid = 0;
        last_scheme = host_scheme();
    }
    cell_t *c = term_cells();
    int rows = term_rows();
    char out[64 * 1024];
    int n = 0;
    int last_attr = -1;
    n += snprintf(out + n, sizeof out - (size_t)n, "\x1b[?25l");
    for (int y = 0; y < rows; y++)
        for (int x = 0; x < TERM_COLS; x++) {
            cell_t v = c[y * TERM_COLS + x];
            if (shown_valid && shown[y * TERM_COLS + x].ch == v.ch && shown[y * TERM_COLS + x].attr == v.attr)
                continue;
            shown[y * TERM_COLS + x] = v;
            n += snprintf(out + n, sizeof out - (size_t)n, "\x1b[%d;%dH", y + 1, x + 1);
            if (v.attr != last_attr) {
                int fr, fg, fb, br, bg, bb;
                rgb(v.attr & 15, &fr, &fg, &fb);
                rgb(v.attr >> 4, &br, &bg, &bb);
                n += snprintf(out + n, sizeof out - (size_t)n, "\x1b[38;2;%d;%d;%dm\x1b[48;2;%d;%d;%dm", fr, fg, fb, br, bg, bb);
                last_attr = v.attr;
            }
            n += snprintf(out + n, sizeof out - (size_t)n, "%s", cp437(v.ch));
            if (n > (int)sizeof out - 256) {
                fwrite(out, 1, (size_t)n, stdout);
                n = 0;
            }
        }
    if (cx >= 0)
        n += snprintf(out + n, sizeof out - (size_t)n, "\x1b[%d;%dH\x1b[?25h", cy + 1, cx + 1);
    fwrite(out, 1, (size_t)n, stdout);
    fflush(stdout);
    shown_valid = 1;
    last_cx = cx;
    last_cy = cy;
    term_clean();
}

/* ---- key decoding (xterm-style sequences) ---- */

static int fkey_from_num(int n)
{
    switch (n) {
    case 11: return KEY_F1; case 12: return KEY_F2; case 13: return KEY_F3; case 14: return KEY_F4;
    case 15: return KEY_F5; case 17: return KEY_F6; case 18: return KEY_F7; case 19: return KEY_F8;
    case 20: return KEY_F9; case 21: return KEY_F10; case 23: return KEY_F11; case 24: return KEY_F12;
    case 1: case 7: return KEY_HOME; case 4: case 8: return KEY_END;
    case 2: return KEY_INSERT; case 3: return KEY_DELETE; case 5: return KEY_PGUP; case 6: return KEY_PGDN;
    }
    return 0;
}

static int mods(int m)
{
    int r = 0;
    if (m <= 1)
        return 0;
    m -= 1;
    if (m & 1)
        r |= KEY_SHIFT;
    if (m & 2)
        r |= KEY_ALT;
    if (m & 4)
        r |= KEY_CTRL;
    return r;
}

/* Shift+F-key in the simulator stands for Fn+F-key */
static int finish(int k)
{
    int b = KEY_BASE(k);
    if (b >= KEY_F1 && b <= KEY_F12 && (k & KEY_SHIFT))
        return (k & ~KEY_SHIFT) | KEY_FN;
    return k;
}

static int decode(const unsigned char *s, int n, int *used)
{
    *used = 1;
    if (s[0] != 0x1b) {
        if (s[0] == 127 || s[0] == 8)
            return KEY_BACKSPACE;
        if (s[0] == 13 || s[0] == 10)
            return KEY_ENTER;
        if (s[0] == 9)
            return KEY_TAB;
        if (s[0] == 0x1c)
            return -1;                                 /* Ctrl+\ quits */
        if (s[0] < 27)
            return KEY_CTRL | ('a' + s[0] - 1);
        return s[0];
    }
    if (n == 1)
        return KEY_ESC;
    if (s[1] == 0x1b) {
        *used = 2;
        return KEY_FN | KEY_ESC;
    }
    if (s[1] == 'O' && n >= 3) {                        /* SS3: F1-F4, Home/End */
        *used = 3;
        switch (s[2]) {
        case 'P': return KEY_F1; case 'Q': return KEY_F2; case 'R': return KEY_F3; case 'S': return KEY_F4;
        case 'H': return KEY_HOME; case 'F': return KEY_END;
        case 'A': return KEY_UP; case 'B': return KEY_DOWN; case 'C': return KEY_RIGHT; case 'D': return KEY_LEFT;
        }
        return 0;
    }
    if (s[1] == '[') {
        int i = 2, a = 0, b = 0, have_b = 0;
        while (i < n && s[i] >= '0' && s[i] <= '9')
            a = a * 10 + (s[i++] - '0');
        if (i < n && s[i] == ';') {
            i++;
            have_b = 1;
            while (i < n && s[i] >= '0' && s[i] <= '9')
                b = b * 10 + (s[i++] - '0');
        }
        if (i >= n)
            return 0;
        *used = i + 1;
        int m = have_b ? mods(b) : 0;
        switch (s[i]) {
        case 'A': return KEY_UP | m;
        case 'B': return KEY_DOWN | m;
        case 'C': return KEY_RIGHT | m;
        case 'D': return KEY_LEFT | m;
        case 'H': return KEY_HOME | m;
        case 'F': return KEY_END | m;
        case 'P': return finish(KEY_F1 | m);
        case 'Q': return finish(KEY_F2 | m);
        case 'R': return finish(KEY_F3 | m);
        case 'S': return finish(KEY_F4 | m);
        case '~': return finish(fkey_from_num(a) | m);
        case 'Z': return KEY_TAB | KEY_SHIFT;
        }
        return 0;
    }
    *used = 2;                                          /* Alt+key */
    return KEY_ALT | s[1];
}

/* a Markdown table cell: | and \ escaped */
static void md_cell(const char *s)
{
    for (; *s; s++) {
        if (*s == '|' || *s == '\\')
            putchar('\\');
        putchar(*s);
    }
}

static void md_row(const char *a, const char *b)
{
    printf("| ");
    md_cell(a);
    printf(" | ");
    md_cell(b);
    printf(" |\n");
}

static void print_sticker(void)
{
    printf("# Pico-COMP hotkeys\n\n<!-- Generated by `comp_sim --sticker > docs/hotkey-sticker.md` from "
           "firmware/core/src/hotkeys.c. Do not edit. -->\n\n| Key | Program / action |\n|---|---|\n");
    for (int i = 0; i < hotkey_count; i++)
        md_row(key_name(hotkeys[i].key), hotkeys[i].label);
    printf("\n| Everywhere | |\n|---|---|\n");
    for (int i = 0; i < key_convention_count; i++)
        md_row(key_conventions[i].keys, key_conventions[i].meaning);
}

int main(int argc, char **argv)
{
    const char *data = "sim-data";
    int rows = 30;
    for (int i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "--data") && i + 1 < argc)
            data = argv[++i];
        else if (!strcmp(argv[i], "--serial") && i + 1 < argc)
            host_serial_device(argv[++i]);
        else if (!strcmp(argv[i], "--rows") && i + 1 < argc)
            rows = atoi(argv[++i]);
        else if (!strcmp(argv[i], "--sticker")) {
            print_sticker();
            return 0;
        } else {
            fprintf(stderr, "usage: comp_sim [--data DIR] [--rows 25|30] [--serial DEV] | --sticker\n");
            return 2;
        }
    }
    struct winsize ws;
    if (isatty(1) && ioctl(1, TIOCGWINSZ, &ws) == 0 && (ws.ws_col < TERM_COLS || ws.ws_row < rows)) {
        fprintf(stderr, "comp_sim needs a terminal of at least %d x %d (this one is %d x %d)\n", TERM_COLS, rows,
                ws.ws_col, ws.ws_row);
        return 1;
    }
    host_init(data);
    term_init(rows);
    raw_mode();
    comp_init();
    unsigned char in[256];
    int pending = 0;
    while (!app_quit_requested()) {
        int r = (int)read(0, in + pending, sizeof in - (size_t)pending);
        if (r > 0)
            pending += r;
        while (pending > 0) {
            int used = 0;
            int k = decode(in, pending, &used);
            memmove(in, in + used, (size_t)(pending - used));
            pending -= used;
            if (k < 0) {
                app_save_all();
                return 0;
            }
            if (k)
                host_push_key(k);
        }
        comp_step();
        render();
    }
    app_save_all();
    return 0;
}
