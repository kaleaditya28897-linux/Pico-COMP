/* Calc: a calculator and BASIC console. Type an expression ("12*3.5", "sqr(2)") and the answer
 * appears; numbered lines build a program (RUN, LIST, SAVE "name", LOAD "name", FILES). Programs live
 * in /emmc/basic. Esc stops a running program. Up/Down recall earlier lines. The answer of the last
 * calculation is in the variable ANS. */
#include <stdio.h>
#include <string.h>

#include "comp/app.h"
#include "comp/basic.h"
#include "comp/keys.h"
#include "comp/mem.h"
#include "comp/services.h"
#include "comp/term.h"
#include "comp/ui.h"
#include "comp/util.h"
#include "comp/vfs.h"

#define SB_LINES 200
#define HIST 32
#define SLICE 2000              /* statements per tick */

static char (*sb)[TERM_COLS + 1];        /* in the app arena: SB_LINES */
static int sb_head, sb_count;   /* ring of finished lines */
static char partial[TERM_COLS + 1];
static int plen;
static ui_input_t in;
static char (*hist)[256];                /* in the app arena: HIST */
static int nhist, hpos;
static int keyq[16], kq_head, kq_tail;
static int scroll;              /* lines scrolled back */

static void push_line(void)
{
    partial[plen] = 0;
    str_copy(sb[(sb_head + sb_count) % SB_LINES], partial, TERM_COLS + 1);
    if (sb_count < SB_LINES)
        sb_count++;
    else
        sb_head = (sb_head + 1) % SB_LINES;
    plen = 0;
    partial[0] = 0;
}

static void con_out(const char *s)
{
    for (; *s; s++) {
        if (*s == '\n')
            push_line();
        else {
            if (plen == TERM_COLS)
                push_line();
            partial[plen++] = *s;
            partial[plen] = 0;
        }
    }
    app_redraw();
}

static void con_cls(void)
{
    sb_count = sb_head = 0;
    plen = 0;
    partial[0] = 0;
    app_redraw();
}

static int con_inkey(void)
{
    if (kq_head == kq_tail)
        return 0;
    int k = keyq[kq_tail];
    kq_tail = (kq_tail + 1) % 16;
    return k;
}

static const basic_io_t io = {con_out, con_cls, con_inkey};

static void calc_draw(void)
{
    int top = term_app_top(), h = term_app_rows();
    /* console lines, then the partial line with the input field after it */
    int avail = h;
    int total = sb_count;
    int first = total - (avail - 1) - scroll;
    if (first < 0)
        first = 0;
    int y = top;
    for (int i = first; i < total && y < top + avail - 1; i++, y++)
        term_puts(0, y, A_NORMAL, sb[(sb_head + i) % SB_LINES]);
    term_puts(0, y, A_NORMAL, partial);
    if (!basic_running() || basic_waiting_input()) {
        if (!scroll) {
            int x = plen;
            if (!plen && !basic_waiting_input()) {
                term_puts(0, y, A_DIM, ">");
                x = 2;
            }
            input_draw(&in, x, y, TERM_COLS - x, A_BRIGHT, true);
        }
    } else
        term_cursor(-1, -1);
    if (basic_running() && !basic_waiting_input())
        app_footer("Esc Break");
    else
        app_footer("Enter Run line|Up/Dn History|PgUp Scroll|^L Clear|^P Print|F1 Help|Esc Back");
}

static void step(void);

static void calc_key(int key)
{
    if (basic_running() && !basic_waiting_input()) {
        if (key == KEY_ESC)
            basic_break();
        else {
            int c = KEY_IS_CHAR(key) ? key : key == KEY_ENTER ? '\r' : key == KEY_BACKSPACE ? 8 : 0;
            if (c && (kq_head + 1) % 16 != kq_tail) {
                keyq[kq_head] = c;
                kq_head = (kq_head + 1) % 16;
            }
        }
        app_redraw();
        return;
    }
    switch (key) {
    case KEY_ESC:
        if (basic_waiting_input())
            basic_break();
        else if (in.len)
            input_set(&in, "");
        else
            app_back();
        break;
    case KEY_ENTER: {
        char line[256];
        str_copy(line, in.buf, sizeof line);
        input_set(&in, "");
        scroll = 0;
        if (!basic_waiting_input()) {
            con_out(plen ? "" : "> ");
            con_out(line);
            con_out("\n");
            if (line[0] && (!nhist || strcmp(hist[(nhist - 1) % HIST], line)))
                str_copy(hist[nhist++ % HIST], line, sizeof hist[0]);
            hpos = nhist;
            basic_enter(line);
        } else
            basic_enter(line);
        step();
        break;
    }
    case KEY_UP:
        if (hpos > 0 && hpos > nhist - HIST) {
            hpos--;
            input_set(&in, hist[hpos % HIST]);
        }
        break;
    case KEY_DOWN:
        if (hpos < nhist) {
            hpos++;
            input_set(&in, hpos < nhist ? hist[hpos % HIST] : "");
        }
        break;
    case KEY_PGUP: scroll = MIN(scroll + term_app_rows() - 2, MAX(0, sb_count - 1)); break;
    case KEY_PGDN: scroll = MAX(0, scroll - (term_app_rows() - 2)); break;
    case KEY_CTRL_('l'): con_cls(); break;
    case KEY_CTRL_('p'): {
        size_t cap, n = 0;
        char *buf = scratch(&cap);
        for (int i = 0; i < sb_count && n + TERM_COLS + 2 < cap; i++)
            n += (size_t)snprintf(buf + n, cap - n, "%s\n", sb[(sb_head + i) % SB_LINES]);
        app_status(print_text("calc", buf, n) >= 0 ? "Printed" : "Printer not ready");
        break;
    }
    case KEY_F1:
        con_out("Calculator: type 2*(3+4), sqr(2), 15% * 80, a=5, a^2.\n"
                "BASIC: numbered lines make a program. RUN LIST NEW SAVE \"x\" LOAD \"x\" FILES\n"
                "KILL \"x\" CONT DELETE 10-50. PRINT INPUT IF/THEN/ELSE GOTO GOSUB FOR/NEXT\n"
                "WHILE/WEND DIM READ/DATA CLS BEEP f,ms PAUSE ms RANDOMIZE INKEY$ TIMER.\n");
        break;
    default:
        if (input_key(&in, key))
            scroll = 0;
        break;
    }
    app_redraw();
}

/* runs a slice; when the program has stopped, keys typed meanwhile go to the input line */
static void step(void)
{
    if (basic_running() && !basic_waiting_input()) {
        basic_run_slice(SLICE);
        app_redraw();
    }
    if (!basic_running() || basic_waiting_input())
        while (kq_head != kq_tail) {
            int k = con_inkey();
            if (k >= ' ' && k < 127)
                input_key(&in, k);
        }
}

static void calc_tick(void) { step(); }

static void calc_enter(const char *arg)
{
    sb = app_mem(sizeof *sb * SB_LINES);
    hist = app_mem(sizeof *hist * HIST);
    sb_head = sb_count = plen = nhist = hpos = scroll = 0;
    partial[0] = 0;
    kq_head = kq_tail = 0;
    input_set(&in, "");
    basic_init(&io);
    con_out("Pico COMP BASIC. Type an expression or a program; F1 for help.\n");
    char p[VFS_PATH_MAX];
    vfs_join(p, sizeof p, vfs_app_dir("basic"), "autosave.bas");
    if (arg && *arg)
        str_copy(p, arg, sizeof p);
    vfs_entry_t e;
    if (vfs_stat(p, &e) == 0) {
        if (basic_load(p) && basic_line_count()) {
            char b[96];
            snprintf(b, sizeof b, "%s (%d lines) is loaded. Type RUN.\n", vfs_basename(p), basic_line_count());
            con_out(b);
        }
    } else if (arg && *arg)
        con_out("?File not found\n");
}

static void calc_leave(void)
{
    /* keep the program in memory; the work file survives a power-off */
    char p[VFS_PATH_MAX];
    vfs_join(p, sizeof p, vfs_app_dir("basic"), "autosave.bas");
    if (basic_line_count())
        basic_save(p);
    else
        vfs_remove(p);
    if (basic_running())
        basic_break();
    term_cursor(-1, -1);
}

const app_t app_calc = {
    .id = "calc", .title = "Calc", .blurb = "Calculator and BASIC programming",
    .enter = calc_enter, .leave = calc_leave, .key = calc_key, .tick = calc_tick, .draw = calc_draw,
    .save = calc_leave,
};
