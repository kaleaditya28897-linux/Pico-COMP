/* Terminal: a VT100 terminal on the serial port (the printer/expansion UART, RTS/CTS), with
 * XMODEM send and receive, capture to a file and plain-text upload. Every key goes to the other
 * side (Esc too); F9 opens the terminal menu, Shift+PgUp/PgDn scroll back, Fn+Esc leaves. */
#include <stdio.h>
#include <string.h>

#include "comp/app.h"
#include "comp/keys.h"
#include "comp/mem.h"
#include "comp/services.h"
#include "comp/sys.h"
#include "comp/term.h"
#include "comp/ui.h"
#include "comp/util.h"
#include "comp/vfs.h"
#include "comp/vt.h"
#include "comp/xmodem.h"

typedef struct {
    vt_t vt;
    xmodem_t xm;
} tstate_t;
static tstate_t *T;

static bool open_ok;
static int scroll;
static vfile_t *capture;
static char capture_path[VFS_PATH_MAX];
static vfile_t *upload;              /* plain-text upload in progress */
static bool xm_active;

static const int speeds[] = {1200, 2400, 4800, 9600, 19200, 38400, 57600, 115200};

static int ser_write(const void *b, size_t n) { return sys_serial_write(b, n); }

static void send_bytes(const char *b, int n)
{
    if (n <= 0)
        return;
    sys_serial_write(b, (size_t)n);
    if (cfg_get_int("term_echo", 0))
        vt_feed(&T->vt, b, (size_t)n);
}

static void open_port(void)
{
    open_ok = sys_serial_open(cfg_get_int("baud", 9600)) == 0;
}

static void stop_capture(void)
{
    if (capture) {
        vf_close(capture);
        capture = NULL;
        app_status("Capture saved");
    }
}

static void terminal_tick(void)
{
    if (!open_ok)
        return;
    uint8_t buf[512];
    for (int round = 0; round < 8; round++) {
        int n = sys_serial_read(buf, sizeof buf);
        if (n <= 0)
            break;
        if (xm_active)
            xm_feed(&T->xm, buf, (size_t)n);
        else {
            vt_feed(&T->vt, buf, (size_t)n);
            if (capture && vf_write(capture, buf, (size_t)n) != n) {
                stop_capture();
                ui_message("Capture stopped: could not write (card full?).");
            }
            if (T->vt.reply_len) {           /* answers to cursor-position queries */
                sys_serial_write(T->vt.reply, (size_t)T->vt.reply_len);
                T->vt.reply_len = 0;
            }
            scroll = 0;
        }
        app_redraw();
    }
    if (xm_active) {
        xm_poll(&T->xm);
        if (T->xm.status != XM_RUNNING) {
            xm_active = false;
            char m[120];
            if (T->xm.status == XM_DONE)
                snprintf(m, sizeof m, "%s %s: %ld bytes.", T->xm.sending ? "Sent" : "Received",
                         vfs_basename(T->xm.path), T->xm.bytes);
            else
                snprintf(m, sizeof m, "Transfer failed: %s.", T->xm.error);
            ui_message(m);
        }
        app_redraw();
    }
    if (upload) {
        /* a slow paced plain-text send: one line per tick so the other side keeps up */
        char line[256];
        int n = vf_gets(upload, line, sizeof line - 2);
        if (n < 0) {
            vf_close(upload);
            upload = NULL;
            app_status("Text sent");
        } else {
            str_cat(line, cfg_get_int("term_crlf", 0) ? "\r\n" : "\r", sizeof line);
            sys_serial_write(line, strlen(line));
        }
    }
}

static void terminal_draw(void)
{
    int top = term_app_top();
    term_fill(0, top, TERM_COLS, 1, ' ', A_INVERSE);
    char st[120];
    if (xm_active)
        snprintf(st, sizeof st, " XMODEM %s %s: %ld bytes   (Esc cancels)", T->xm.sending ? "sending" : "receiving",
                 vfs_basename(T->xm.path), T->xm.bytes);
    else
        snprintf(st, sizeof st, " Serial %d 8N1%s%s%s%s", cfg_get_int("baud", 9600), open_ok ? "" : "  (not open)",
                 cfg_get_int("term_echo", 0) ? "  echo" : "", capture ? "  capturing to " : "",
                 capture ? vfs_basename(capture_path) : "");
    term_puts(0, top, A_INVERSE, st);
    term_puts(TERM_COLS - 22, top, A_INVERSE, scroll ? "  SCROLLED BACK  " : "  F9 Menu  Fn+Esc Exit");
    vt_draw(&T->vt, 0, top + 1, scroll, !xm_active && !ui_dialog_active());
    app_footer("");
}

/* ---------- menu ---------- */

enum { M_RECV, M_SEND, M_TEXT, M_CAPTURE, M_ECHO, M_CRLF, M_SPEED, M_CLEAR, M_PRINT, M_LEAVE, M_COUNT };
static char menu_text[M_COUNT][48];
static const char *menu_items[M_COUNT];

static void recv_cb(const char *name, void *ctx)
{
    (void)ctx;
    if (!name || !*name)
        return;
    char p[VFS_PATH_MAX];
    if (name[0] == '/')
        str_copy(p, name, sizeof p);
    else
        vfs_join(p, sizeof p, vfs_app_dir("received"), name);
    if (!xm_receive(&T->xm, p, ser_write)) {
        ui_message("Could not create that file.");
        return;
    }
    xm_active = true;
}

static void send_cb(const char *p, void *ctx)
{
    (void)ctx;
    if (!p)
        return;
    if (!xm_send(&T->xm, p, ser_write)) {
        ui_message("Could not open that file.");
        return;
    }
    xm_active = true;
    app_status("Start the receiver on the other side");
}

static void text_cb(const char *p, void *ctx)
{
    (void)ctx;
    if (!p)
        return;
    upload = vf_open(p, "r");
    if (!upload)
        ui_message("Could not open that file.");
}

static void capture_cb(const char *name, void *ctx)
{
    (void)ctx;
    if (!name || !*name)
        return;
    if (name[0] == '/')
        str_copy(capture_path, name, sizeof capture_path);
    else
        vfs_join(capture_path, sizeof capture_path, vfs_app_dir("received"), name);
    capture = vf_open(capture_path, "a");
    if (!capture)
        ui_message("Could not open the capture file.");
}

static void speed_cb(int i, void *ctx)
{
    (void)ctx;
    if (i < 0)
        return;
    cfg_set_int("baud", speeds[i]);
    sys_serial_close();
    open_port();
}

static void menu_cb(int i, void *ctx)
{
    (void)ctx;
    switch (i) {
    case M_RECV: ui_prompt("Receive (XMODEM) into file", "", recv_cb, NULL); break;
    case M_SEND: ui_pick_file("Send which file (XMODEM)?", HOME, NULL, false, send_cb, NULL); break;
    case M_TEXT: ui_pick_file("Type which text file?", vfs_app_dir("docs"), NULL, false, text_cb, NULL); break;
    case M_CAPTURE:
        if (capture)
            stop_capture();
        else {
            char d[16], n[40];
            fmt_date(d, sizeof d, local_now());
            snprintf(n, sizeof n, "capture-%s.txt", d);
            ui_prompt("Capture everything received into", n, capture_cb, NULL);
        }
        break;
    case M_ECHO: cfg_set_int("term_echo", !cfg_get_int("term_echo", 0)); break;
    case M_CRLF: cfg_set_int("term_crlf", !cfg_get_int("term_crlf", 0)); break;
    case M_SPEED: {
        static char sp[8][12];
        static const char *items[8];
        int sel = 3;
        for (int k = 0; k < 8; k++) {
            snprintf(sp[k], sizeof sp[k], "%d", speeds[k]);
            items[k] = sp[k];
            if (speeds[k] == cfg_get_int("baud", 9600))
                sel = k;
        }
        ui_choose("Speed (bits per second)", items, 8, sel, speed_cb, NULL);
        break;
    }
    case M_CLEAR: vt_feed(&T->vt, "\x1b[2J\x1b[H", 7); break;
    case M_PRINT: {
        size_t cap;
        char *buf = scratch(&cap);
        size_t n = vt_text(&T->vt, buf, cap);
        app_status(print_text("terminal", buf, n) >= 0 ? "Printed" : "Printer not ready");
        break;
    }
    case M_LEAVE: app_back(); break;
    }
    app_redraw();
}

static void open_menu(void)
{
    snprintf(menu_text[M_RECV], 48, "Receive a file (XMODEM)");
    snprintf(menu_text[M_SEND], 48, "Send a file (XMODEM)");
    snprintf(menu_text[M_TEXT], 48, "Type a text file to the other side");
    snprintf(menu_text[M_CAPTURE], 48, capture ? "Stop capturing" : "Capture to a file");
    snprintf(menu_text[M_ECHO], 48, "Local echo: %s", cfg_get_int("term_echo", 0) ? "on" : "off");
    snprintf(menu_text[M_CRLF], 48, "Enter sends: %s", cfg_get_int("term_crlf", 0) ? "CR LF" : "CR");
    snprintf(menu_text[M_SPEED], 48, "Speed: %d", cfg_get_int("baud", 9600));
    snprintf(menu_text[M_CLEAR], 48, "Clear the screen");
    snprintf(menu_text[M_PRINT], 48, "Print the screen and scrollback");
    snprintf(menu_text[M_LEAVE], 48, "Leave the terminal");
    for (int i = 0; i < M_COUNT; i++)
        menu_items[i] = menu_text[i];
    ui_choose("Terminal", menu_items, M_COUNT, 0, menu_cb, NULL);
}

static void terminal_key(int key)
{
    if (xm_active) {
        if (key == KEY_ESC) {
            xm_cancel(&T->xm);
            xm_active = false;
            ui_message("Transfer cancelled.");
        }
        return;
    }
    if (key == KEY_F9) {
        open_menu();
        return;
    }
    if (key == (KEY_SHIFT | KEY_PGUP)) {
        scroll += T->vt.rows / 2;
        if (scroll > T->vt.back_n)
            scroll = T->vt.back_n;
        app_redraw();
        return;
    }
    if (key == (KEY_SHIFT | KEY_PGDN)) {
        scroll -= T->vt.rows / 2;
        if (scroll < 0)
            scroll = 0;
        app_redraw();
        return;
    }
    if (!open_ok) {
        open_port();
        if (!open_ok) {
            app_status("The serial port is not available");
            return;
        }
    }
    char b[16];
    int n;
    if (key == KEY_ENTER && cfg_get_int("term_crlf", 0)) {
        b[0] = '\r';
        b[1] = '\n';
        n = 2;
    } else
        n = vt_key(&T->vt, key, b, sizeof b);
    send_bytes(b, n);
    scroll = 0;
    app_redraw();
}

static void terminal_enter(const char *arg)
{
    (void)arg;
    T = app_mem(sizeof *T);
    vt_init(&T->vt, term_app_rows() - 1);
    xm_active = false;
    scroll = 0;
    open_port();
}

static void terminal_leave(void)
{
    if (xm_active)
        xm_cancel(&T->xm);
    xm_active = false;
    stop_capture();
    if (upload) {
        vf_close(upload);
        upload = NULL;
    }
    sys_serial_close();
    term_cursor(-1, -1);
}

const app_t app_terminal = {
    .id = "terminal", .title = "Terminal", .blurb = "Serial terminal (VT100) with XMODEM",
    .enter = terminal_enter, .leave = terminal_leave, .key = terminal_key, .tick = terminal_tick,
    .draw = terminal_draw,
};
