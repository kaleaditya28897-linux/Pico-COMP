/* Remote: SSH and Telnet to other computers, in the same VT100/xterm terminal as the serial
 * Terminal. A list of saved hosts (/emmc/remote/hosts.txt); Enter connects. SSH signs in with this
 * device's own Ed25519 key (F8 makes and shows it, for the server's ~/.ssh/authorized_keys) or a
 * password. New host keys are confirmed once and remembered; a changed key is refused, as OpenSSH
 * does, until F7 forgets the old one. Telnet is unencrypted: for BBSes and old machines on the
 * desk; those can be set to CP437. In a session every key goes to the host except F9 (menu) and
 * Shift+PgUp/PgDn (scroll back); Fn+Esc leaves. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "comp/app.h"
#include "comp/keys.h"
#include "comp/mem.h"
#include "comp/services.h"
#include "comp/ssh.h"
#include "comp/stream.h"
#include "comp/sys.h"
#include "comp/term.h"
#include "comp/ui.h"
#include "comp/util.h"
#include "comp/vfs.h"
#include "comp/vt.h"

#define MAXHOSTS 30
#define HOSTS_FILE "/emmc/remote/hosts.txt"

typedef struct {
    char name[40], host[80], user[48];
    int port;
    bool telnet, cp437;
} rhost_t;

typedef struct {
    rhost_t h[MAXHOSTS];
    int n;
    vt_t vt;
    ssh_t ssh;
    stream_t *s;
    char text[VT_COLS * (VT_ROWS + VT_SCROLLBACK) + VT_ROWS + VT_SCROLLBACK + 8];
} rstate_t;

_Static_assert(sizeof(rstate_t) + STREAM_SIZE + 1024 < APP_ARENA, "remote does not fit the arena");

static rstate_t *R;
static ui_list_t hl;
static bool in_session, ended, asked;
static rhost_t cur;
static int scroll;
static char end_msg[200];
static char ahead[256];                 /* typed before the session was open */
static size_t ahead_len;
static bool key_screen;
static char key_line[140];
/* telnet */
static int tn_state, tn_cmd;
static bool tn_local[256], tn_remote[256];
static uint8_t tn_sb[64];
static int tn_sbl;

/* ---------- the host list ---------- */

static void load_hosts(void)
{
    R->n = 0;
    vfile_t *f = vf_open(HOSTS_FILE, "r");
    if (!f)
        return;
    char line[300];
    while (R->n < MAXHOSTS && vf_gets(f, line, sizeof line) >= 0) {
        char *fl[6];
        if (line[0] == '#' || str_split(line, '\t', fl, 6) < 6)
            continue;
        rhost_t *h = &R->h[R->n++];
        str_copy(h->name, fl[0], sizeof h->name);
        h->telnet = !strcmp(fl[1], "telnet");
        str_copy(h->host, fl[2], sizeof h->host);
        h->port = atoi(fl[3]);
        str_copy(h->user, fl[4], sizeof h->user);
        h->cp437 = !strcmp(fl[5], "cp437");
    }
    vf_close(f);
    hl.count = R->n;
    list_fix(&hl);
}

static void save_hosts(void)
{
    vfs_mkdirs("/emmc/remote");
    vfile_t *f = vfs_create(HOSTS_FILE);
    if (!f)
        return;
    bool ok = vf_printf(f, "# name, ssh/telnet, host, port, user, utf8/cp437 (tab-separated)\n") >= 0;
    for (int i = 0; ok && i < R->n; i++) {
        rhost_t *h = &R->h[i];
        ok = vf_printf(f, "%s\t%s\t%s\t%d\t%s\t%s\n", h->name, h->telnet ? "telnet" : "ssh", h->host, h->port, h->user,
                       h->cp437 ? "cp437" : "utf8") >= 0;
    }
    if (vfs_commit(f, HOSTS_FILE, ok) != 0)
        app_status("Could not save the list");
}

/* ---------- the session ---------- */

static void raw_send(const void *b, size_t n)
{
    bool ready = cur.telnet ? stream_state(R->s) == STREAM_OPEN : R->ssh.state == SSH_OPEN;
    if (!ready || ahead_len) {                  /* keep it (in order) until the session is open */
        size_t k = MIN(n, sizeof ahead - ahead_len);
        memcpy(ahead + ahead_len, b, k);
        ahead_len += k;
        return;
    }
    if (cur.telnet) {
        if (stream_write(R->s, b, n) < 0 && ahead_len + n <= sizeof ahead) {
            memcpy(ahead + ahead_len, b, n);
            ahead_len += n;
        }
        return;
    }
    const char *p = b;
    while (n) {
        int k = ssh_send(&R->ssh, p, n);
        if (k <= 0)
            break;
        p += k;
        n -= (size_t)k;
    }
    if (n && ahead_len + n <= sizeof ahead) {     /* the window or the queue is full: later */
        memcpy(ahead + ahead_len, p, n);
        ahead_len += n;
    }
}

/* keystrokes: telnet doubles 0xFF */
static void send_keys(const char *b, size_t n)
{
    if (!cur.telnet) {
        raw_send(b, n);
        return;
    }
    for (size_t i = 0; i < n; i++) {
        if ((uint8_t)b[i] == 0xFF)
            raw_send("\xff\xff", 2);
        else
            raw_send(b + i, 1);
    }
}

static void feed(const char *b, size_t n)
{
    vt_feed(&R->vt, b, n);
    if (R->vt.reply_len) {                      /* cursor position reports */
        send_keys(R->vt.reply, (size_t)R->vt.reply_len);
        R->vt.reply_len = 0;
    }
    scroll = 0;
    app_redraw();
}

/* sends what was typed ahead, as far as the session takes it */
static void drain_ahead(void)
{
    if (!ahead_len)
        return;
    size_t done = 0;
    if (cur.telnet) {
        if (stream_state(R->s) == STREAM_OPEN && stream_write(R->s, ahead, ahead_len) >= 0)
            done = ahead_len;
    } else if (R->ssh.state == SSH_OPEN) {
        while (done < ahead_len) {
            int k = ssh_send(&R->ssh, ahead + done, ahead_len - done);
            if (k <= 0)
                break;
            done += (size_t)k;
        }
    }
    memmove(ahead, ahead + done, ahead_len - done);
    ahead_len -= done;
}

static void ssh_data(void *ctx, const char *b, size_t n)
{
    (void)ctx;
    feed(b, n);
}

enum { IAC = 255, DONT = 254, DO = 253, WONT = 252, WILL = 251, SB = 250, SE = 240 };
enum { TO_BINARY = 0, TO_ECHO = 1, TO_SGA = 3, TO_TTYPE = 24, TO_NAWS = 31 };

static void tn_opt(uint8_t cmd, uint8_t opt)
{
    uint8_t b[3] = {IAC, cmd, opt};
    stream_write(R->s, b, 3);
}

static void tn_naws(void)
{
    uint8_t b[9] = {IAC, SB, TO_NAWS, 0, VT_COLS, 0, (uint8_t)R->vt.rows, IAC, SE};
    stream_write(R->s, b, sizeof b);
}

/* option negotiation without loops: answer only when the state changes (RFC 1143's idea) */
static void tn_command(uint8_t cmd, uint8_t opt)
{
    switch (cmd) {
    case WILL:
        if (opt != TO_ECHO && opt != TO_SGA && opt != TO_BINARY)
            tn_opt(DONT, opt);
        else if (!tn_remote[opt]) {
            tn_remote[opt] = true;
            tn_opt(DO, opt);
        }
        break;
    case WONT:
        if (tn_remote[opt]) {
            tn_remote[opt] = false;
            tn_opt(DONT, opt);
        }
        break;
    case DO: {
        bool can = opt == TO_TTYPE || opt == TO_NAWS || opt == TO_SGA || opt == TO_BINARY;
        if (!can) {
            tn_opt(WONT, opt);
            break;
        }
        if (!tn_local[opt]) {
            tn_local[opt] = true;
            tn_opt(WILL, opt);
        }
        if (opt == TO_NAWS)
            tn_naws();
        break;
    }
    case DONT:
        if (tn_local[opt]) {
            tn_local[opt] = false;
            tn_opt(WONT, opt);
        }
        break;
    }
}

static void tn_input(const uint8_t *b, size_t n)
{
    char out[1100];
    size_t o = 0;
    for (size_t i = 0; i < n; i++) {
        uint8_t c = b[i];
        switch (tn_state) {
        case 0:
            if (c == IAC)
                tn_state = 1;
            else
                out[o++] = (char)c;
            break;
        case 1:                                 /* after IAC */
            if (c == IAC) {
                out[o++] = (char)c;
                tn_state = 0;
            } else if (c >= WILL && c <= DONT) {
                tn_cmd = c;
                tn_state = 2;
            } else if (c == SB) {
                tn_sbl = 0;
                tn_state = 3;
            } else
                tn_state = 0;                   /* NOP, GA, ...: nothing to do */
            break;
        case 2:
            tn_command((uint8_t)tn_cmd, c);
            tn_state = 0;
            break;
        case 3:                                 /* subnegotiation */
            if (c == IAC)
                tn_state = 4;
            else if (tn_sbl < (int)sizeof tn_sb)
                tn_sb[tn_sbl++] = c;
            break;
        case 4:
            if (c == SE) {
                if (tn_sbl >= 2 && tn_sb[0] == TO_TTYPE && tn_sb[1] == 1) {   /* SEND */
                    static const uint8_t is[] = {IAC, SB, TO_TTYPE, 0, 'X', 'T', 'E', 'R', 'M', IAC, SE};
                    stream_write(R->s, is, sizeof is);
                }
                tn_state = 0;
            } else {
                if (c == IAC && tn_sbl < (int)sizeof tn_sb)
                    tn_sb[tn_sbl++] = c;
                tn_state = 3;
            }
            break;
        }
        if (o >= sizeof out - 2) {
            feed(out, o);
            o = 0;
        }
    }
    if (o)
        feed(out, o);
}

/* the session is over: why, in the terminal itself (the status bar is too narrow) */
static void end_session(const char *why)
{
    str_copy(end_msg, why, sizeof end_msg);
    ended = true;
    net_need(NET_WEB, false);
    char t[260];
    char u[400];
    snprintf(t, sizeof t, "\r\n\r\n*** %s\r\n*** Enter connects again, Esc returns to the list.\r\n", why);
    size_t n = R->vt.cp437 ? strlen(t) : cp437_to_utf8(t, strlen(t), u, sizeof u);
    vt_feed(&R->vt, R->vt.cp437 ? t : u, n);
    app_redraw();
}

static void connect_to(const rhost_t *h)
{
    cur = *h;
    in_session = true;
    ended = asked = false;
    scroll = 0;
    ahead_len = 0;
    end_msg[0] = 0;
    vt_init(&R->vt, term_app_rows() - 1);
    R->vt.cp437 = cur.cp437;
    net_need(NET_WEB, true);
    if (cur.telnet) {
        tn_state = 0;
        memset(tn_local, 0, sizeof tn_local);
        memset(tn_remote, 0, sizeof tn_remote);
        if (!stream_connect(R->s, cur.host, cur.port, TLS_NONE))
            end_session(stream_error(R->s));
    } else {
        R->ssh.on_data = ssh_data;
        ssh_start(&R->ssh, R->s, cur.host, cur.port, cur.user, VT_COLS, R->vt.rows);
    }
    app_redraw();
}

static void disconnect(void)
{
    if (cur.telnet)
        stream_close(R->s);
    else
        ssh_close(&R->ssh);
    ended = true;
    net_need(NET_WEB, false);
}

static void answer_cb(const char *text, void *ctx)
{
    (void)ctx;
    asked = false;
    if (!text) {
        ssh_answer(&R->ssh, NULL);
        return;
    }
    char u[600];
    cp437_to_utf8(text, strlen(text), u, sizeof u);
    ssh_answer(&R->ssh, u);
}

static void hostkey_cb(bool yes, void *ctx)
{
    (void)ctx;
    asked = false;
    ssh_hostkey_decision(&R->ssh, yes);
}

static void remote_poll(void)
{
    if (!in_session || ended)
        return;
    if (cur.telnet) {
        stream_poll(R->s);
        stream_state_t st = stream_state(R->s);
        if (st == STREAM_ERROR || st == STREAM_CLOSED) {
            char why[160];
            str_copy(why, st == STREAM_ERROR ? stream_error(R->s) : "Connection closed", sizeof why);
            stream_close(R->s);
            end_session(why);
            return;
        }
        uint8_t b[1024];
        for (int k = 0; k < 8; k++) {
            int r = stream_read(R->s, b, sizeof b);
            if (r <= 0)
                break;
            tn_input(b, (size_t)r);
        }
        drain_ahead();
        return;
    }
    ssh_state_t before = R->ssh.state;
    ssh_poll(&R->ssh);
    drain_ahead();
    ssh_t *c = &R->ssh;
    if (c->state != before)
        app_redraw();
    if (c->state == SSH_ASK_HOSTKEY && !asked) {
        asked = true;
        static char q[300];
        if (c->host_changed) {
            snprintf(q, sizeof q,
                     "The key of %s has CHANGED since the last connection. Someone may be intercepting it, or the "
                     "server was reinstalled. Not connected. If you know why it changed, F7 in the list forgets "
                     "the old key. New key: %s",
                     cur.host, c->host_fp);
            ssh_hostkey_decision(c, false);
            str_copy(c->error, "Refused: the server's key has changed (see above)", sizeof c->error);
            asked = false;
            ui_message(q);
        } else {
            snprintf(q, sizeof q, "First connection to %s. Its key fingerprint is %s. Trust it and connect?", cur.host,
                     c->host_fp);
            ui_confirm(q, hostkey_cb, NULL);
        }
    } else if (c->state == SSH_ASK && !asked) {
        asked = true;
        static char p[200];
        str_copy(p, c->prompt, sizeof p);
        if (c->prompt_echo)
            ui_prompt(p, "", answer_cb, NULL);
        else
            ui_password(p, answer_cb, NULL);
    }
    if (c->state == SSH_FAILED || c->state == SSH_CLOSED) {
        char why[200];
        if (c->state == SSH_FAILED)
            str_copy(why, c->error, sizeof why);
        else if (c->exit_status > 0)
            snprintf(why, sizeof why, "Connection closed (exit status %d)", c->exit_status);
        else
            str_copy(why, "Connection closed", sizeof why);
        end_session(why);
    }
}

/* ---------- drawing ---------- */

static void host_item(int i, char *out, int n, uint8_t *attr, void *ctx)
{
    (void)ctx;
    (void)attr;
    rhost_t *h = &R->h[i];
    char where[140];
    if (h->telnet)
        snprintf(where, sizeof where, "telnet %s%s", h->host, h->cp437 ? "  (CP437)" : "");
    else
        snprintf(where, sizeof where, "ssh %s@%s", h->user, h->host);
    if ((h->telnet && h->port != 23) || (!h->telnet && h->port != 22))
        snprintf(where + strlen(where), sizeof where - strlen(where), "  port %d", h->port);
    snprintf(out, (size_t)n, " %-24.24s  %s", h->name, where);
}

static const char *session_note(void)
{
    if (ended)
        return "Disconnected";
    if (cur.telnet)
        return stream_state(R->s) == STREAM_OPEN ? "" : "Connecting...";
    switch (R->ssh.state) {
    case SSH_CONNECTING: return "Connecting...";
    case SSH_ASK_HOSTKEY: return "Checking the server's key";
    case SSH_SIGNING_IN:
    case SSH_ASK: return "Signing in...";
    default: return "";
    }
}

static void remote_draw(void)
{
    int top = term_app_top();
    if (!in_session) {
        term_clear_app(A_NORMAL);
        term_cursor(-1, -1);
        term_fill(0, top, TERM_COLS, 1, ' ', A_INVERSE);
        term_puts(1, top, A_INVERSE, "Remote: SSH and Telnet");
        if (key_screen) {
            int y = top + 3;
            ui_center(y, A_BRIGHT, "This device's SSH key");
            ui_wrap(4, y + 2, TERM_COLS - 8, 3, A_NORMAL,
                    "To sign in without a password, add this line to ~/.ssh/authorized_keys on the server. It is also "
                    "saved as /emmc/remote/id_ed25519.pub, which the Sync app can fetch.");
            /* the line itself, broken only between its three parts */
            char t[140];
            str_copy(t, key_line, sizeof t);
            char *fl[3];
            if (str_split(t, ' ', fl, 3) == 3) {
                term_puts(4, y + 6, A_BRIGHT, fl[0]);
                term_puts(4, y + 7, A_BRIGHT, fl[1]);
                term_puts(4, y + 8, A_BRIGHT, fl[2]);
            }
            ui_center(y + 11, A_DIM, "(one line, with single spaces between the three parts)");
            app_footer("Ctrl+P Print|Esc Back");
            return;
        }
        list_draw(&hl, 0, top + 1, TERM_COLS, term_app_rows() - 1, host_item, NULL);
        if (!R->n) {
            ui_center(top + 6, A_NORMAL, "No saved computers yet: N adds one.");
            ui_center(top + 8, A_DIM, "For key sign-in, F8 shows this device's key for the server's authorized_keys.");
        }
        app_footer("F1 Help|Enter Connect|N New|E Edit|Del Delete|F7 Forget key|F8 My key|Esc Back");
        return;
    }
    term_fill(0, top, TERM_COLS, 1, ' ', A_INVERSE);
    char st[160];
    if (cur.telnet)
        snprintf(st, sizeof st, " Telnet %s  %s", cur.host, session_note());
    else
        snprintf(st, sizeof st, " SSH %s@%s  %s", cur.user, cur.host, session_note());
    term_printf(0, top, A_INVERSE, "%.*s", TERM_COLS - 24, st);
    term_puts(TERM_COLS - 23, top, A_INVERSE,
              scroll ? "   SCROLLED BACK      " : ended ? " Enter Again  Esc List" : "  F9 Menu  Fn+Esc Exit");
    vt_draw(&R->vt, 0, top + 1, scroll, !ended && !ui_dialog_active() && !scroll);
    app_footer("");
}

/* ---------- keys ---------- */

static const char help[] =
    "REMOTE\n\n"
    "Saved computers: Enter connects, N adds, E edits, Del removes. SSH is encrypted; Telnet is not\n"
    "(use it for BBSes and machines on your own desk; set CP437 for old BBSes).\n\n"
    "SSH signs in with a password, or with this device's key: F8 shows it (and saves it as\n"
    "/emmc/remote/id_ed25519.pub); add that line to ~/.ssh/authorized_keys on the server.\n"
    "A new server's key is confirmed once; if it ever changes the connection is refused until\n"
    "F7 forgets it (only do that if you know why it changed).\n\n"
    "In a session every key goes to the computer, Esc included. F9: menu. Shift+PgUp/PgDn: scroll\n"
    "back. Fn+Esc: leave (it disconnects).";

static rhost_t edit;
static int edit_i, edit_step;
static void edit_next(void);

static void edit_text_cb(const char *text, void *ctx)
{
    (void)ctx;
    if (!text) {
        edit_step = 0;
        return;
    }
    switch (edit_step) {
    case 2: {                                   /* address: host or host:port, or user@host */
        char t[140];
        str_copy(t, text, sizeof t);
        str_trim(t);
        char *at = strchr(t, '@');
        char *h = t;
        if (at && !edit.telnet) {
            *at = 0;
            str_copy(edit.user, t, sizeof edit.user);
            h = at + 1;
        }
        char *colon = strrchr(h, ':');
        if (colon && !strchr(colon + 1, ':') && atoi(colon + 1) > 0) {
            edit.port = atoi(colon + 1);
            *colon = 0;
        }
        if (!*h) {
            app_status("An address is needed");
            edit_step = 0;
            return;
        }
        str_copy(edit.host, h, sizeof edit.host);
        break;
    }
    case 3: str_copy(edit.user, text, sizeof edit.user); break;
    case 4: str_copy(edit.name, *text ? text : edit.host, sizeof edit.name); break;
    }
    edit_next();
}

static void edit_index_cb(int i, void *ctx)
{
    (void)ctx;
    if (i < 0) {
        edit_step = 0;
        return;
    }
    if (edit_step == 1) {
        bool was = edit.telnet;
        edit.telnet = i == 1;
        if (edit.telnet != was || !edit.port)
            edit.port = edit.telnet ? 23 : 22;
    } else if (edit_step == 5)
        edit.cp437 = i == 1;
    edit_next();
}

static void edit_next(void)
{
    static const char *const kinds[] = {"SSH (encrypted)", "Telnet (not encrypted)"};
    static const char *const sets[] = {"UTF-8 (most computers)", "CP437 (old BBSes)"};
    static char addr[140];
    switch (edit_step++) {
    case 0: ui_choose("Connect with", kinds, 2, edit.telnet, edit_index_cb, NULL); return;
    case 1:
        if ((edit.telnet && edit.port == 23) || (!edit.telnet && edit.port == 22) || !edit.host[0])
            str_copy(addr, edit.host, sizeof addr);
        else
            snprintf(addr, sizeof addr, "%s:%d", edit.host, edit.port);
        ui_prompt(edit.telnet ? "Address (host or host:port)" : "Address (host, host:port or user@host)", addr,
                  edit_text_cb, NULL);
        return;
    case 2:
        if (edit.telnet) {
            edit_step++;
            edit_next();
            return;
        }
        ui_prompt("User name on that computer", edit.user, edit_text_cb, NULL);
        return;
    case 3: ui_prompt("Name for the list", edit.name[0] ? edit.name : edit.host, edit_text_cb, NULL); return;
    case 4:
        if (edit.telnet) {
            ui_choose("Characters", sets, 2, edit.cp437, edit_index_cb, NULL);
            return;
        }
        edit_step++;
        /* fall through */
    default:
        edit_step = 0;
        if (!edit.telnet && !edit.user[0]) {
            app_status("SSH needs a user name");
            return;
        }
        if (edit_i < 0) {
            if (R->n == MAXHOSTS) {
                app_status("The list is full");
                return;
            }
            edit_i = R->n++;
        }
        R->h[edit_i] = edit;
        save_hosts();
        hl.count = R->n;
        hl.sel = edit_i;
        list_fix(&hl);
        app_redraw();
        return;
    }
}

static void delete_cb(bool yes, void *ctx)
{
    (void)ctx;
    if (!yes || hl.sel < 0 || hl.sel >= R->n)
        return;
    memmove(&R->h[hl.sel], &R->h[hl.sel + 1], sizeof R->h[0] * (size_t)(R->n - hl.sel - 1));
    R->n--;
    save_hosts();
    hl.count = R->n;
    list_fix(&hl);
    app_redraw();
}

static void forget_cb(bool yes, void *ctx)
{
    (void)ctx;
    if (yes && hl.sel >= 0 && hl.sel < R->n) {
        ssh_forget_host(R->h[hl.sel].host, R->h[hl.sel].port);
        app_status("Forgotten: the next connection asks again");
    }
}

static void show_key(void)
{
    uint8_t k[64];
    if (!ssh_client_key(k, true)) {
        app_status("Could not make a key (is the storage full?)");
        return;
    }
    ssh_pub_line(k + 32, key_line, sizeof key_line);
    memset(k, 0, sizeof k);
    key_screen = true;
    app_redraw();
}

static void menu_cb(int i, void *ctx)
{
    (void)ctx;
    switch (i) {
    case 0: {
        char b[8];
        int n = vt_key(&R->vt, KEY_F9, b, sizeof b);
        send_keys(b, (size_t)n);
        break;
    }
    case 1: {
        size_t n = vt_text(&R->vt, R->text, sizeof R->text);
        int pages = print_text(cur.name, R->text, n);
        app_status(pages < 0 ? "Printing failed" : "Printed");
        break;
    }
    case 2: {
        size_t n = vt_text(&R->vt, R->text, sizeof R->text);
        char p[VFS_PATH_MAX], name[40];
        snprintf(name, sizeof name, "session-%08lx.txt", (unsigned long)sys_time());
        vfs_join(p, sizeof p, vfs_app_dir("remote"), name);
        app_status(vfs_write_all(p, R->text, n) == 0 ? "Saved in /emmc/remote" : "Could not save");
        break;
    }
    case 3: disconnect(); break;
    }
    app_redraw();
}

static void remote_key(int key)
{
    if (key_screen) {
        if (key == KEY_CTRL_('p'))
            app_status(print_text("SSH key", key_line, strlen(key_line)) < 0 ? "Printing failed" : "Printed");
        else if (key == KEY_ESC || key == KEY_ENTER) {
            key_screen = false;
            app_redraw();
        }
        return;
    }
    if (!in_session) {
        switch (key) {
        case KEY_F1: ui_message(help); return;
        case KEY_ESC: app_back(); return;
        case KEY_ENTER:
            if (hl.sel >= 0 && hl.sel < R->n)
                connect_to(&R->h[hl.sel]);
            return;
        case 'n': case 'N':
            memset(&edit, 0, sizeof edit);
            edit.port = 22;
            edit_i = -1;
            edit_step = 0;
            edit_next();
            return;
        case 'e': case 'E':
            if (hl.sel >= 0 && hl.sel < R->n) {
                edit = R->h[hl.sel];
                edit_i = hl.sel;
                edit_step = 0;
                edit_next();
            }
            return;
        case KEY_DELETE:
            if (hl.sel >= 0 && hl.sel < R->n)
                ui_confirm("Remove this computer from the list?", delete_cb, NULL);
            return;
        case KEY_F7:
            if (hl.sel >= 0 && hl.sel < R->n && !R->h[hl.sel].telnet)
                ui_confirm("Forget the saved key of this server? Only if you know why it changed.", forget_cb, NULL);
            return;
        case KEY_F8: show_key(); return;
        default:
            if (list_key(&hl, key))
                app_redraw();
            return;
        }
    }
    if (ended) {
        if (key == KEY_ENTER)
            connect_to(&cur);
        else if (key == KEY_ESC) {
            in_session = false;
            app_redraw();
        }
        return;
    }
    if (key == KEY_F9) {
        static const char *const items[] = {"Send F9 to the computer", "Print the screen", "Save the screen to a file",
                                            "Disconnect"};
        ui_choose("Session", items, 4, 0, menu_cb, NULL);
        return;
    }
    if (key == (KEY_SHIFT | KEY_PGUP) || key == (KEY_SHIFT | KEY_PGDN)) {
        scroll += key == (KEY_SHIFT | KEY_PGUP) ? R->vt.rows / 2 : -R->vt.rows / 2;
        scroll = MAX(0, MIN(scroll, R->vt.back_n));
        app_redraw();
        return;
    }
    char b[16];
    int n;
    if (key == KEY_ENTER && cur.telnet && !tn_local[TO_BINARY]) {
        b[0] = '\r';
        b[1] = '\n';
        n = 2;
    } else
        n = vt_key(&R->vt, key, b, sizeof b);
    if (n > 0) {
        send_keys(b, (size_t)n);
        if (scroll) {
            scroll = 0;
            app_redraw();
        }
    }
}

static void remote_enter(const char *arg)
{
    (void)arg;
    R = app_mem(sizeof *R);
    R->s = stream_alloc();
    in_session = key_screen = false;
    memset(&hl, 0, sizeof hl);
    load_hosts();
    hl.sel = R->n ? 0 : -1;
}

static void remote_leave(void)
{
    if (in_session && !ended)
        disconnect();
    in_session = false;
    term_cursor(-1, -1);
}

const app_t app_remote = {
    .id = "remote", .title = "Remote", .blurb = "SSH and Telnet to other computers",
    .enter = remote_enter, .leave = remote_leave, .key = remote_key, .draw = remote_draw, .poll = remote_poll,
};
