/* Chat: an IRC client that stays connected in the background (Libera.Chat by default, TLS, SASL
 * sign-in). Channels and private conversations are buffers; F2 / Shift+F2 move between them. A
 * message that names you, or a private one, beeps and shows in the status bar while you are
 * elsewhere. Its memory is static (about 26 KB): the app arena belongs to the app in front. */
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "comp/app.h"
#include "comp/keys.h"
#include "comp/services.h"
#include "comp/stream.h"
#include "comp/sys.h"
#include "comp/term.h"
#include "comp/ui.h"
#include "comp/util.h"

#define LOG_SIZE (16 * 1024)
#define MAXBUF 10
#define LINE_MAX 600

enum { R_MSG, R_MINE, R_INFO, R_MENTION, R_ACTION };
enum { C_OFF, C_CONNECTING, C_REGISTERING, C_ONLINE, C_RETRY };

typedef struct {
    char name[48];
    uint16_t unread;
    bool mention, joined, wanted;   /* wanted: rejoin after a reconnect */
} buf_t;

static _Alignas(8) unsigned char stream_mem[STREAM_SIZE];
static stream_t *S;
static buf_t bufs[MAXBUF];
static int nbufs, cur;
static char logbuf[LOG_SIZE];
static size_t log_len;
static int cstate = C_OFF;
static char mynick[32];
static ui_input_t in;
static int scroll;                  /* display lines up from the bottom */
static uint32_t retry_at, sent_at;
static bool quitting, in_front, sasl;

/* ---------- the message log: records [buf][kind][len16][text] ---------- */

static size_t strip_irc(char *s, size_t n)
{
    size_t o = 0;
    for (size_t i = 0; i < n; i++) {
        unsigned char c = (unsigned char)s[i];
        if (c == 0x02 || c == 0x0F || c == 0x16 || c == 0x1D || c == 0x1F || c == 0x1E || c == 0x11)
            continue;                           /* bold, reset, reverse, italic, underline, strike, mono */
        if (c == 0x03) {                        /* colour: \x03[NN[,NN]] */
            int k = 0;
            while (k < 2 && i + 1 < n && s[i + 1] >= '0' && s[i + 1] <= '9') {
                i++;
                k++;
            }
            if (k && i + 2 < n && s[i + 1] == ',' && s[i + 2] >= '0' && s[i + 2] <= '9') {
                i += 2;
                if (i + 1 < n && s[i + 1] >= '0' && s[i + 1] <= '9')
                    i++;
            }
            continue;
        }
        if (c < 32)
            continue;
        s[o++] = (char)c;
    }
    return o;
}

static void log_add(int b, int kind, const char *fmt, ...) __attribute__((format(printf, 3, 4)));
static void log_add(int b, int kind, const char *fmt, ...)
{
    char t[LINE_MAX + 64];
    char tm[8];
    fmt_time(tm, sizeof tm, local_now());
    int p = snprintf(t, sizeof t, "%s ", local_now() > 86400 ? tm : "");
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(t + p, sizeof t - (size_t)p, fmt, ap);
    va_end(ap);
    size_t n = strlen(t);
    n = utf8_fold(t, n);
    n = strip_irc(t, n);
    size_t rec = 4 + n;
    if (rec > LOG_SIZE / 4)
        return;
    if (log_len + rec > LOG_SIZE) {             /* drop the oldest quarter */
        size_t drop = 0;
        while (drop < LOG_SIZE / 4 || log_len - drop + rec > LOG_SIZE)
            drop += 4 + (size_t)((uint8_t)logbuf[drop + 2] | (uint8_t)logbuf[drop + 3] << 8);
        memmove(logbuf, logbuf + drop, log_len - drop);
        log_len -= drop;
    }
    logbuf[log_len] = (char)b;
    logbuf[log_len + 1] = (char)kind;
    logbuf[log_len + 2] = (char)(n & 0xFF);
    logbuf[log_len + 3] = (char)(n >> 8);
    memcpy(logbuf + log_len + 4, t, n);
    log_len += rec;
    if (b != cur || !in_front) {
        if (kind != R_INFO && bufs[b].unread < 999)
            bufs[b].unread++;
        if (kind == R_MENTION)
            bufs[b].mention = true;
    } else
        scroll = scroll ? scroll + 1 : 0;       /* keep the reader's place when scrolled back */
    if (in_front)
        app_redraw();
}

/* ---------- buffers ---------- */

static int find_buf(const char *name)
{
    for (int i = 0; i < nbufs; i++)
        if (str_iequal(bufs[i].name, name))
            return i;
    return -1;
}

static int get_buf(const char *name)
{
    int i = find_buf(name);
    if (i >= 0)
        return i;
    if (nbufs == MAXBUF)
        return 0;                               /* full: the server buffer takes it */
    memset(&bufs[nbufs], 0, sizeof bufs[0]);
    str_copy(bufs[nbufs].name, name, sizeof bufs[0].name);
    return nbufs++;
}

static void drop_buf(int b)
{
    if (b <= 0 || b >= nbufs)
        return;
    /* the log keeps its records; renumber them */
    for (size_t o = 0; o < log_len;) {
        size_t n = (uint8_t)logbuf[o + 2] | (size_t)(uint8_t)logbuf[o + 3] << 8;
        int rb = (uint8_t)logbuf[o];
        if (rb == b)
            logbuf[o] = (char)0xFF;             /* orphaned: never shown */
        else if (rb > b && rb != 0xFF)
            logbuf[o] = (char)(rb - 1);
        o += 4 + n;
    }
    memmove(&bufs[b], &bufs[b + 1], sizeof bufs[0] * (size_t)(nbufs - b - 1));
    nbufs--;
    if (cur >= nbufs)
        cur = nbufs - 1;
}

static void select_buf(int b)
{
    cur = (b + nbufs) % nbufs;
    bufs[cur].unread = 0;
    bufs[cur].mention = false;
    scroll = 0;
    app_redraw();
}

static bool is_channel(const char *s) { return *s == '#' || *s == '&'; }

/* ---------- the connection ---------- */

static void send_line(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
static void send_line(const char *fmt, ...)
{
    char t[LINE_MAX];
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(t, sizeof t - 2, fmt, ap);
    va_end(ap);
    if (n < 0)
        return;
    if (n > (int)sizeof t - 3)
        n = (int)sizeof t - 3;
    t[n++] = '\r';
    t[n++] = '\n';
    if (stream_write(S, t, (size_t)n) < 0)
        log_add(0, R_INFO, "-- not sent: the connection is busy");
    sent_at = sys_ms();
}

static void connect_now(void)
{
    if (!S) {
        S = (stream_t *)stream_mem;
        stream_init(S);
    }
    const char *server = cfg_get("chat_server", "irc.libera.chat");
    int tls = cfg_get_int("chat_tls", 1);
    int port = cfg_get_int("chat_port", tls ? 6697 : 6667);
    if (!nbufs) {
        nbufs = 1;
        memset(&bufs[0], 0, sizeof bufs[0]);
    }
    str_copy(bufs[0].name, server, sizeof bufs[0].name);
    str_copy(mynick, cfg_get("chat_nick", "comp"), sizeof mynick);
    quitting = false;
    net_need(NET_CHAT, true);
    log_add(0, R_INFO, "-- connecting to %s:%d%s", server, port, tls ? " (secure)" : "");
    cstate = C_CONNECTING;
    if (!stream_connect(S, server, port, tls ? TLS_VERIFY : TLS_NONE)) {
        log_add(0, R_INFO, "-- %s", stream_error(S));
        cstate = C_OFF;
        net_need(NET_CHAT, false);
    }
}

static void disconnected(const char *why)
{
    for (int i = 0; i < nbufs; i++)
        bufs[i].joined = false;
    stream_close(S);
    if (quitting) {
        log_add(cur, R_INFO, "-- disconnected");
        cstate = C_OFF;
        net_need(NET_CHAT, false);
    } else {
        log_add(0, R_INFO, "-- disconnected: %s; trying again in 30 s", why);
        if (cur)
            log_add(cur, R_INFO, "-- disconnected: %s", why);
        cstate = C_RETRY;
        retry_at = sys_ms() + 30000;
    }
}

static void notify(const char *from, const char *text)
{
    char m[96];
    snprintf(m, sizeof m, "Chat: <%s> %s", from, text);
    m[utf8_fold(m, strlen(m))] = 0;
    app_status(m);
    if (cfg_get_int("chat_beep", 1))
        sys_beep(1760, 60);
}

/* ---------- messages from the server ---------- */

typedef struct {
    char *nick;            /* the sender (prefix up to '!') */
    char *cmd;
    char *p[15];
    int np;
} msg_t;

static void parse(char *line, msg_t *m)
{
    memset(m, 0, sizeof *m);
    if (*line == '@') {                         /* IRCv3 tags */
        line = strchr(line, ' ');
        if (!line)
            return;
        while (*line == ' ')
            line++;
    }
    if (*line == ':') {
        m->nick = line + 1;
        line = strchr(line, ' ');
        if (!line)
            return;
        *line++ = 0;
        char *bang = strchr(m->nick, '!');
        if (bang)
            *bang = 0;
    }
    while (*line == ' ')
        line++;
    m->cmd = line;
    while (*line && *line != ' ')
        line++;
    while (*line == ' ' && m->np < 15) {
        *line++ = 0;
        while (*line == ' ')
            line++;
        if (!*line)
            break;
        if (*line == ':') {
            m->p[m->np++] = line + 1;
            break;
        }
        m->p[m->np++] = line;
        while (*line && *line != ' ')
            line++;
    }
    if (!m->nick)
        m->nick = "";
}

static const char *last(const msg_t *m) { return m->np ? m->p[m->np - 1] : ""; }

static void join_wanted(void)
{
    char list[256];
    str_copy(list, cfg_get("chat_channels", ""), sizeof list);
    char *f[16];
    int n = str_split(list, ',', f, 16);
    for (int i = 0; i < n; i++) {
        str_trim(f[i]);
        if (*f[i] && find_buf(f[i]) < 0)
            bufs[get_buf(f[i])].wanted = true;
    }
    for (int i = 1; i < nbufs; i++)
        if (bufs[i].wanted && is_channel(bufs[i].name))
            send_line("JOIN %s", bufs[i].name);
}

static void on_privmsg(msg_t *m, bool notice)
{
    if (m->np < 2)
        return;
    const char *target = m->p[0];
    char *text = m->p[1];
    bool to_me = str_iequal(target, mynick);
    int b;
    if (!*m->nick || strchr(m->nick, '.'))
        b = notice && !is_channel(target) ? 0 : get_buf(target);   /* from the server */
    else
        b = to_me ? (notice ? (cur ? cur : 0) : get_buf(m->nick)) : get_buf(target);
    bool action = !strncmp(text, "\x01" "ACTION ", 8);
    if (text[0] == '\x01' && !action) {         /* other CTCP: answer VERSION, ignore the rest */
        if (!notice && !strncmp(text, "\x01VERSION", 8))
            send_line("NOTICE %s :\x01VERSION Pico-COMP chat\x01", m->nick);
        return;
    }
    if (action) {
        text += 8;
        char *e = strchr(text, '\x01');
        if (e)
            *e = 0;
    }
    bool mention = (to_me && !notice) || str_istr(text, mynick);
    int kind = mention ? R_MENTION : action ? R_ACTION : R_MSG;
    if (action)
        log_add(b, kind, "* %s %s", m->nick, text);
    else if (notice)
        log_add(b, kind, "-%s- %s", *m->nick ? m->nick : "server", text);
    else
        log_add(b, kind, "<%s> %s", m->nick, text);
    if (mention && (!in_front || b != cur))
        notify(m->nick, text);
}

static void on_line(char *line)
{
    msg_t m;
    parse(line, &m);
    if (!m.cmd || !*m.cmd)
        return;
    int num = (m.cmd[0] >= '0' && m.cmd[0] <= '9') ? atoi(m.cmd) : -1;
    bool quiet = cfg_get_int("chat_quiet", 1);
    if (!strcmp(m.cmd, "PING"))
        send_line("PONG :%s", last(&m));
    else if (!strcmp(m.cmd, "CAP") && m.np >= 3) {
        if (!strcmp(m.p[1], "ACK") && str_istr(m.p[2], "sasl"))
            send_line("AUTHENTICATE PLAIN");
        else if (!strcmp(m.p[1], "NAK")) {
            log_add(0, R_INFO, "-- the server does not offer sign-in (SASL)");
            send_line("CAP END");
        }
    } else if (!strcmp(m.cmd, "AUTHENTICATE") && !strcmp(last(&m), "+")) {
        char raw[200], enc[300];
        const char *acct = cfg_get("chat_account", "");
        if (!*acct)
            acct = cfg_get("chat_nick", mynick);
        const char *pw = cfg_get("chat_pass", "");
        size_t al = strlen(acct), pl = strlen(pw);
        if (2 * al + pl + 2 < sizeof raw) {
            memcpy(raw, acct, al);
            raw[al] = 0;
            memcpy(raw + al + 1, acct, al);
            raw[2 * al + 1] = 0;
            memcpy(raw + 2 * al + 2, pw, pl);
            base64_encode(raw, 2 * al + 2 + pl, enc, sizeof enc);
            send_line("AUTHENTICATE %s", enc);
        } else
            send_line("AUTHENTICATE *");
    } else if (num == 903) {
        log_add(0, R_INFO, "-- signed in");
        send_line("CAP END");
    } else if (num == 904 || num == 905 || num == 902) {
        log_add(0, R_INFO, "-- sign-in failed: check the account and password (Chat, F9)");
        send_line("CAP END");
    } else if (num == 1) {
        cstate = C_ONLINE;
        if (m.np)
            str_copy(mynick, m.p[0], sizeof mynick);
        log_add(0, R_INFO, "-- %s", last(&m));
        join_wanted();
    } else if (num == 433 || num == 432) {
        if (cstate != C_ONLINE) {
            size_t l = strlen(mynick);
            if (l < sizeof mynick - 1) {
                mynick[l] = '_';
                mynick[l + 1] = 0;
            }
            send_line("NICK %s", mynick);
        }
        log_add(cur, R_INFO, "-- that nickname is taken");
    } else if (!strcmp(m.cmd, "JOIN") && m.np) {
        int b = get_buf(m.p[0]);
        if (str_iequal(m.nick, mynick)) {
            bufs[b].joined = bufs[b].wanted = true;
            log_add(b, R_INFO, "-- you joined %s", m.p[0]);
        } else if (!quiet)
            log_add(b, R_INFO, "-- %s joined", m.nick);
    } else if ((!strcmp(m.cmd, "PART") || !strcmp(m.cmd, "KICK")) && m.np) {
        int b = find_buf(m.p[0]);
        bool me = !strcmp(m.cmd, "KICK") ? m.np > 1 && str_iequal(m.p[1], mynick) : str_iequal(m.nick, mynick);
        if (b >= 0) {
            if (me) {
                bufs[b].joined = bufs[b].wanted = false;
                log_add(b, R_INFO, "-- you left %s", m.p[0]);
            } else if (!quiet)
                log_add(b, R_INFO, "-- %s left", !strcmp(m.cmd, "KICK") && m.np > 1 ? m.p[1] : m.nick);
        }
    } else if (!strcmp(m.cmd, "NICK") && m.np) {
        if (str_iequal(m.nick, mynick)) {
            str_copy(mynick, m.p[0], sizeof mynick);
            log_add(cur, R_INFO, "-- you are now %s", mynick);
        }
        int q = find_buf(m.nick);
        if (q > 0)
            str_copy(bufs[q].name, m.p[0], sizeof bufs[q].name);
    } else if (!strcmp(m.cmd, "PRIVMSG"))
        on_privmsg(&m, false);
    else if (!strcmp(m.cmd, "NOTICE"))
        on_privmsg(&m, true);
    else if (!strcmp(m.cmd, "TOPIC") && m.np >= 2)
        log_add(get_buf(m.p[0]), R_INFO, "-- %s set the topic: %s", m.nick, m.p[1]);
    else if (num == 332 && m.np >= 3)
        log_add(get_buf(m.p[1]), R_INFO, "-- topic: %s", m.p[2]);
    else if (num == 353 && m.np >= 4)
        log_add(get_buf(m.p[2]), R_INFO, "-- here: %s", m.p[3]);
    else if (!strcmp(m.cmd, "ERROR"))
        log_add(0, R_INFO, "-- %s", last(&m));
    else if (num == 366 || num == 333 || num == 4 || num == 5 || num == 376 || num == 375)
        ;                                       /* end of names, topic set-by, server details, MOTD frame */
    else if (num >= 400 && num < 600)
        log_add(cur, R_INFO, "-- %s", last(&m));
    else if (num > 0)
        log_add(0, R_INFO, "%s", last(&m));
    else if (!strcmp(m.cmd, "QUIT") || !strcmp(m.cmd, "MODE"))
        ;
    else
        log_add(0, R_INFO, "%s %s", m.cmd, last(&m));
}

static void chat_poll(void)
{
    if (cstate == C_OFF)
        return;
    if (cstate == C_RETRY) {
        if ((int32_t)(sys_ms() - retry_at) >= 0)
            connect_now();
        return;
    }
    stream_poll(S);
    stream_state_t st = stream_state(S);
    if (st == STREAM_ERROR || st == STREAM_CLOSED) {
        disconnected(st == STREAM_ERROR ? stream_error(S) : "the server closed the connection");
        return;
    }
    if (st != STREAM_OPEN)
        return;
    if (cstate == C_CONNECTING) {
        cstate = C_REGISTERING;
        sasl = *cfg_get("chat_pass", "") != 0;
        if (sasl)
            send_line("CAP REQ :sasl");
        send_line("NICK %s", mynick);
        send_line("USER %s 0 * :Pico-COMP", mynick);
    }
    char line[LINE_MAX];
    for (int k = 0; k < 40 && stream_gets(S, line, sizeof line) >= 0; k++)
        on_line(line);
    /* keep idle connections honest: a PING of our own every 4 minutes of silence */
    if (cstate == C_ONLINE && sys_ms() - sent_at > 240000)
        send_line("PING :comp");
}

/* ---------- commands ---------- */

static void say(const char *text)
{
    if (!cur) {
        log_add(0, R_INFO, "-- this is the server window: /join #channel or /msg nick text");
        return;
    }
    if (cstate != C_ONLINE) {
        log_add(cur, R_INFO, "-- not connected");
        return;
    }
    send_line("PRIVMSG %s :%s", bufs[cur].name, text);
    log_add(cur, R_MINE, "<%s> %s", mynick, text);
}

static const char help[] =
    "CHAT (IRC)\n\n"
    "Type and press Enter to talk in this window. Esc leaves; the chat stays connected.\n"
    "F2 / Shift+F2  next / previous window     PgUp / PgDn  scroll back\n"
    "F9  server, nickname and sign-in          Ctrl+W  close this window\n\n"
    "/join #channel   /part   /msg nick text   /query nick   /me does something\n"
    "/nick name   /topic text   /names   /connect   /quit   /raw IRC-LINE";

static void command(char *c)
{
    char *arg = strchr(c, ' ');
    if (arg) {
        *arg++ = 0;
        while (*arg == ' ')
            arg++;
    } else
        arg = c + strlen(c);
    bool online = cstate == C_ONLINE;
    if (str_iequal(c, "join") || str_iequal(c, "j")) {
        if (!*arg)
            return;
        char ch[48];
        snprintf(ch, sizeof ch, "%s%s", is_channel(arg) ? "" : "#", arg);
        int b = get_buf(ch);
        bufs[b].wanted = true;
        select_buf(b);
        if (online)
            send_line("JOIN %s", ch);
    } else if (str_iequal(c, "part") || str_iequal(c, "leave")) {
        if (cur && is_channel(bufs[cur].name) && online)
            send_line("PART %s :%s", bufs[cur].name, *arg ? arg : "Bye");
    } else if (str_iequal(c, "msg") || str_iequal(c, "query")) {
        char *text = strchr(arg, ' ');
        if (text)
            *text++ = 0;
        if (!*arg)
            return;
        int b = get_buf(arg);
        select_buf(b);
        if (text && *text)
            say(text);
    } else if (str_iequal(c, "me")) {
        if (cur && online) {
            send_line("PRIVMSG %s :\x01" "ACTION %s\x01", bufs[cur].name, arg);
            log_add(cur, R_MINE, "* %s %s", mynick, arg);
        }
    } else if (str_iequal(c, "nick")) {
        if (*arg) {
            cfg_set("chat_nick", arg);
            cfg_save();
            if (online)
                send_line("NICK %s", arg);
        }
    } else if (str_iequal(c, "topic")) {
        if (cur && online)
            send_line(*arg ? "TOPIC %s :%s" : "TOPIC %s%s", bufs[cur].name, arg);
    } else if (str_iequal(c, "names")) {
        if (cur && online)
            send_line("NAMES %s", bufs[cur].name);
    } else if (str_iequal(c, "quit") || str_iequal(c, "disconnect")) {
        if (cstate == C_OFF)
            return;
        quitting = true;
        if (online)
            send_line("QUIT :%s", *arg ? arg : "Pico-COMP");
        else
            disconnected("");
    } else if (str_iequal(c, "connect") || str_iequal(c, "reconnect")) {
        if (cstate != C_OFF) {
            quitting = true;
            disconnected("");
        }
        connect_now();
    } else if (str_iequal(c, "raw") || str_iequal(c, "quote")) {
        if (online && *arg)
            send_line("%s", arg);
    } else if (str_iequal(c, "close")) {
        if (cur && is_channel(bufs[cur].name) && bufs[cur].joined && online)
            send_line("PART %s", bufs[cur].name);
        drop_buf(cur);
    } else if (str_iequal(c, "help"))
        ui_message(help);
    else
        log_add(cur, R_INFO, "-- unknown command /%s (F1 lists them)", c);
}

/* ---------- set-up ---------- */

static int setup_step;

static void setup_next(void);

static void setup_cb(const char *text, void *ctx)
{
    (void)ctx;
    if (!text) {
        setup_step = 0;
        return;
    }
    static const char *const keys[] = {"chat_server", "chat_nick", "chat_pass", "chat_channels"};
    cfg_set(keys[setup_step - 1], text);
    setup_next();
}

static void setup_next(void)
{
    switch (setup_step++) {
    case 0: ui_prompt("IRC server", cfg_get("chat_server", "irc.libera.chat"), setup_cb, NULL); break;
    case 1: ui_prompt("Your nickname", cfg_get("chat_nick", ""), setup_cb, NULL); break;
    case 2: ui_password("Account password (empty: no sign-in)", setup_cb, NULL); break;
    case 3: ui_prompt("Channels to join (comma-separated)", cfg_get("chat_channels", ""), setup_cb, NULL); break;
    default:
        setup_step = 0;
        cfg_set_int("chat_tls", 1);
        cfg_save();
        command((char[]){"connect"});
        break;
    }
}

/* ---------- drawing ---------- */

static uint16_t idx[1024];

static void chat_draw(void)
{
    term_clear_app(A_NORMAL);
    int top = term_app_top(), bottom = term_app_bottom();
    /* the window bar */
    term_fill(0, top, TERM_COLS, 1, ' ', A_INVERSE);
    int x = 0;
    for (int i = 0; i < nbufs && x < TERM_COLS - 2; i++) {
        char t[64];
        snprintf(t, sizeof t, " %s%s ", i ? bufs[i].name : "server",
                 bufs[i].mention ? "!" : bufs[i].unread ? "*" : "");
        x += term_putsn(x, top, i == cur ? A_SELECT : A_INVERSE, t, TERM_COLS - x);
    }
    const char *state = cstate == C_ONLINE ? "" : cstate == C_RETRY ? "offline" : cstate == C_OFF ? "not connected" : "connecting";
    if (*state && (int)strlen(state) + 2 < TERM_COLS - x)
        term_puts(TERM_COLS - (int)strlen(state) - 1, top, A_INVERSE, state);
    if (!nbufs) {
        ui_center(top + 6, A_BRIGHT, "C H A T");
        ui_center(top + 9, A_NORMAL, "Talk on IRC: Libera.Chat and other networks.");
        ui_center(top + 11, A_DIM, "Press Enter to set up your nickname and channels.");
        app_footer("Enter Set up|F1 Help|Esc Back");
        term_cursor(-1, -1);
        return;
    }
    /* messages of this window, bottom up */
    int n = 0;
    for (size_t o = 0; o < log_len && n < (int)COUNT(idx);) {
        size_t len = (uint8_t)logbuf[o + 2] | (size_t)(uint8_t)logbuf[o + 3] << 8;
        if ((uint8_t)logbuf[o] == cur)
            idx[n++] = (uint16_t)o;
        o += 4 + len;
    }
    int rows = bottom - top - 1, w = TERM_COLS - 1;
    int y = bottom - 1 + scroll;                /* the row the next line (going up) lands on */
    for (int k = n - 1; k >= 0 && y >= top + 1; k--) {
        size_t o = idx[k];
        size_t len = (uint8_t)logbuf[o + 2] | (size_t)(uint8_t)logbuf[o + 3] << 8;
        const char *t = logbuf + o + 4;
        int kind = logbuf[o + 1];
        uint8_t a = kind == R_INFO ? A_DIM : kind == R_MENTION || kind == R_MINE ? A_BRIGHT : A_NORMAL;
        /* wrap: first line w wide, the rest indented 6 */
        int lines = 1;
        for (size_t r = len > (size_t)w ? len - (size_t)w : 0; r > 0; r = r > (size_t)(w - 6) ? r - (size_t)(w - 6) : 0)
            lines++;
        for (int ln = lines - 1; ln >= 0; ln--, y--) {
            if (y > bottom - 1 || y < top + 1)
                continue;
            size_t from = ln ? (size_t)w + (size_t)(ln - 1) * (size_t)(w - 6) : 0;
            size_t cnt = ln ? (size_t)(w - 6) : (size_t)w;
            if (from >= len)
                continue;
            if (from + cnt > len)
                cnt = len - from;
            char buf[TERM_COLS + 1];
            memcpy(buf, t + from, cnt);
            buf[cnt] = 0;
            term_puts(ln ? 6 : 0, y, a, buf);
        }
    }
    if (scroll > 0) {
        char m[40];
        snprintf(m, sizeof m, " %d lines below - PgDn ", scroll);
        term_puts(TERM_COLS - (int)strlen(m), bottom - 1, A_INVERSE, m);
    }
    (void)rows;
    /* the input line */
    char pfx[56];
    snprintf(pfx, sizeof pfx, "%s> ", cur ? bufs[cur].name : "");
    int pl = term_puts(0, bottom, A_BRIGHT, pfx);
    input_draw(&in, pl, bottom, TERM_COLS - pl, A_NORMAL, !ui_dialog_active());
    app_footer("F1 Help|F2 Next window|PgUp Back|F9 Set up|Ctrl+W Close|Esc Leave");
}

/* ---------- keys ---------- */

static void chat_key(int key)
{
    if (!nbufs) {
        if (key == KEY_ENTER || key == KEY_F9)
            setup_next();
        else if (key == KEY_ESC)
            app_back();
        else if (key == KEY_F1)
            ui_message(help);
        return;
    }
    int page = term_app_rows() - 3;
    switch (key) {
    case KEY_ESC: app_back(); return;
    case KEY_F1: ui_message(help); return;
    case KEY_F2: select_buf(cur + 1); return;
    case KEY_SHIFT | KEY_F2: select_buf(cur - 1); return;
    case KEY_F9: setup_step = 0; setup_next(); return;
    case KEY_PGUP: scroll += page; break;
    case KEY_PGDN: scroll = MAX(0, scroll - page); break;
    case KEY_CTRL_('w'): {
        char c[] = "close";
        command(c);
        break;
    }
    case KEY_ENTER: {
        if (!in.len)
            return;
        char t[sizeof in.buf];
        str_copy(t, in.buf, sizeof t);
        input_set(&in, "");
        scroll = 0;
        if (t[0] == '/' && t[1] != '/')
            command(t + 1);
        else
            say(t[0] == '/' ? t + 1 : t);
        break;
    }
    default:
        if (!input_key(&in, key))
            return;
    }
    app_redraw();
}

static void chat_enter(const char *arg)
{
    (void)arg;
    in_front = true;
    if (nbufs) {
        bufs[cur].unread = 0;
        bufs[cur].mention = false;
    }
    if (nbufs && cstate == C_OFF && !quitting)
        connect_now();
    else if (!nbufs && *cfg_get("chat_nick", ""))
        connect_now();
}

static void chat_leave(void)
{
    in_front = false;
    term_cursor(-1, -1);
}

const app_t app_chat = {
    .id = "chat", .title = "Chat", .blurb = "IRC: talk on Libera.Chat and other networks",
    .enter = chat_enter, .leave = chat_leave, .key = chat_key, .draw = chat_draw, .poll = chat_poll,
    .background = true,
};
