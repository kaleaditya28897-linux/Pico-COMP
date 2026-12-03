/* Chat: IRC and Matrix, connected in the background. IRC: Libera.Chat by default, TLS, SASL sign-in.
 * Matrix: any homeserver, password or access-token sign-in, encrypted rooms too (matrix.h). Each
 * network has a window of its own for its messages; channels, rooms and private conversations are
 * further windows. F2 / Shift+F2 move between them, F3 lists them. A message that names you, or a
 * private one, beeps and shows in the status bar while you are elsewhere. Memory is static (about
 * 30 KB here plus the Matrix client's 40 KB): the app arena belongs to the app in front. */
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "comp/app.h"
#include "comp/keys.h"
#include "comp/matrix.h"
#include "comp/services.h"
#include "comp/stream.h"
#include "comp/sys.h"
#include "comp/term.h"
#include "comp/tz.h"
#include "comp/ui.h"
#include "comp/util.h"

#define LOG_SIZE (16 * 1024)
#define MAXBUF 32
#define LINE_MAX 600
#define PIECE 400                   /* a long Matrix message is shown in pieces of this many bytes */

enum { R_MSG, R_MINE, R_INFO, R_MENTION, R_ACTION };
enum { C_OFF, C_CONNECTING, C_REGISTERING, C_ONLINE, C_RETRY };
enum { N_IRC, N_MX };

typedef struct {
    char name[48];
    char id[MX_ID_MAX];             /* Matrix room ID */
    uint8_t net;
    bool status;                    /* the network's own window */
    bool hidden;                    /* closed (Matrix): comes back with the next message */
    uint16_t unread;
    bool mention, joined, wanted;   /* IRC wanted: rejoin after a reconnect */
    bool direct, encrypted;
    int64_t last_ts;                /* Matrix: the newest message shown, to drop repeats */
    uint32_t last_hash;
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
static bool mx_quit;                /* Matrix disconnected on request: stays off until /connect */
static char invites[4][MX_ID_MAX];  /* Matrix invitations, the newest last */
static int ninvites;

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

/* how the next log_add is recorded: quiet (no unread count, no unhiding), with the given local
 * time, or as a continuation line without a time */
static bool log_quiet, log_bare;
static time_t log_at;

static void log_add(int b, int kind, const char *fmt, ...) __attribute__((format(printf, 3, 4)));
static void log_add(int b, int kind, const char *fmt, ...)
{
    char t[LINE_MAX + 64];
    char tm[8];
    time_t when = log_at ? log_at : local_now();
    fmt_time(tm, sizeof tm, when);
    int p = log_bare ? snprintf(t, sizeof t, "      ") : snprintf(t, sizeof t, "%s ", when > 86400 ? tm : "");
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(t + p, sizeof t - (size_t)p, fmt, ap);
    va_end(ap);
    size_t n = strlen(t);
    n = utf8_fold(t, n);
    n = strip_irc(t, n);
    size_t rec = 4 + n;
    if (b < 0 || b >= nbufs || rec > LOG_SIZE / 4)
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
    if (!log_quiet && kind != R_INFO)
        bufs[b].hidden = false;
    if (b != cur || !in_front) {
        if (!log_quiet && kind != R_INFO && bufs[b].unread < 999)
            bufs[b].unread++;
        if (!log_quiet && kind == R_MENTION)
            bufs[b].mention = true;
    } else
        scroll = scroll ? scroll + 1 : 0;       /* keep the reader's place when scrolled back */
    if (in_front)
        app_redraw();
}

/* ---------- windows ---------- */

static int find_status(int net)
{
    for (int i = 0; i < nbufs; i++)
        if (bufs[i].status && bufs[i].net == net)
            return i;
    return -1;
}

static int status_buf(int net)
{
    int i = find_status(net);
    if (i >= 0 || nbufs == MAXBUF)
        return i >= 0 ? i : 0;
    memset(&bufs[nbufs], 0, sizeof bufs[0]);
    str_copy(bufs[nbufs].name, net == N_IRC ? "IRC" : "Matrix", sizeof bufs[0].name);
    bufs[nbufs].net = (uint8_t)net;
    bufs[nbufs].status = true;
    return nbufs++;
}

/* a new window, keeping room for both networks' own windows; -1 when full */
static int new_buf(int net, const char *name, const char *id)
{
    int reserve = (find_status(N_IRC) < 0) + (find_status(N_MX) < 0);
    if (nbufs + reserve >= MAXBUF)
        return -1;
    memset(&bufs[nbufs], 0, sizeof bufs[0]);
    str_copy(bufs[nbufs].name, name, sizeof bufs[0].name);
    str_copy(bufs[nbufs].id, id, sizeof bufs[0].id);
    bufs[nbufs].net = (uint8_t)net;
    return nbufs++;
}

static int srv(void) { return status_buf(N_IRC); }
static int irc_here(void) { return bufs[cur].net == N_IRC && nbufs ? cur : srv(); }

static int irc_find(const char *name)
{
    for (int i = 0; i < nbufs; i++)
        if (bufs[i].net == N_IRC && !bufs[i].status && str_iequal(bufs[i].name, name))
            return i;
    return -1;
}

static int irc_buf(const char *name)
{
    int i = irc_find(name);
    if (i < 0)
        i = new_buf(N_IRC, name, "");
    return i >= 0 ? i : srv();                  /* full: the IRC window takes it */
}

static int mx_find(const char *id)
{
    for (int i = 0; i < nbufs; i++)
        if (bufs[i].net == N_MX && !bufs[i].status && !strcmp(bufs[i].id, id))
            return i;
    return -1;
}

static int mx_buf(const char *id)
{
    int i = mx_find(id);
    if (i < 0)
        i = new_buf(N_MX, id, id);
    return i >= 0 ? i : status_buf(N_MX);
}

static void drop_buf(int b)
{
    if (b < 0 || b >= nbufs || bufs[b].status)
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
    if (cur > b || cur >= nbufs)
        cur = cur > 0 ? cur - 1 : 0;
}

static void select_buf(int b)
{
    if (!nbufs)
        return;
    cur = (b % nbufs + nbufs) % nbufs;
    bufs[cur].hidden = false;
    bufs[cur].unread = 0;
    bufs[cur].mention = false;
    scroll = 0;
    app_redraw();
}

/* the next window that is not hidden, going dir (+1 / -1) */
static void step_buf(int dir)
{
    for (int k = 1; k <= nbufs; k++) {
        int b = ((cur + dir * k) % nbufs + nbufs) % nbufs;
        if (!bufs[b].hidden) {
            select_buf(b);
            return;
        }
    }
}

static bool is_channel(const char *s) { return *s == '#' || *s == '&'; }

/* ---------- IRC: the connection ---------- */

static void send_line(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
static void send_line(const char *fmt, ...)
{
    char t[LINE_MAX], u[LINE_MAX * 2];
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(t, sizeof t, fmt, ap);
    va_end(ap);
    if (n < 0)
        return;
    size_t ul = cp437_to_utf8(t, strlen(t), u, sizeof u - 2);   /* the screen's text goes out as UTF-8 */
    if (ul > 510) {                             /* IRC's limit, at a character boundary */
        ul = 510;
        while (ul && ((uint8_t)u[ul] & 0xC0) == 0x80)
            ul--;
    }
    u[ul++] = '\r';
    u[ul++] = '\n';
    if (stream_write(S, u, ul) < 0)
        log_add(srv(), R_INFO, "-- not sent: the connection is busy");
    sent_at = sys_ms();
}

static bool irc_configured(void) { return *cfg_get("chat_nick", "") != 0; }

static void connect_now(void)
{
    if (!S) {
        S = (stream_t *)stream_mem;
        stream_init(S);
    }
    const char *server = cfg_get("chat_server", "irc.libera.chat");
    int tls = cfg_get_int("chat_tls", 1);
    int port = cfg_get_int("chat_port", tls ? 6697 : 6667);
    str_copy(mynick, cfg_get("chat_nick", "comp"), sizeof mynick);
    quitting = false;
    net_need(NET_CHAT, true);
    log_add(srv(), R_INFO, "-- connecting to %s:%d%s", server, port, tls ? " (secure)" : "");
    cstate = C_CONNECTING;
    if (!stream_connect(S, server, port, tls ? TLS_VERIFY : TLS_NONE)) {
        log_add(srv(), R_INFO, "-- %s", stream_error(S));
        cstate = C_OFF;
        net_need(NET_CHAT, false);
    }
}

static void disconnected(const char *why)
{
    for (int i = 0; i < nbufs; i++)
        if (bufs[i].net == N_IRC)
            bufs[i].joined = false;
    stream_close(S);
    bool here = bufs[cur].net == N_IRC && !bufs[cur].status;
    if (quitting) {
        log_add(here ? cur : srv(), R_INFO, "-- disconnected");
        cstate = C_OFF;
        net_need(NET_CHAT, false);
    } else {
        log_add(srv(), R_INFO, "-- disconnected: %s; trying again in 30 s", why);
        if (here)
            log_add(cur, R_INFO, "-- disconnected: %s", why);
        cstate = C_RETRY;
        retry_at = sys_ms() + 30000;
    }
}

static void notify(const char *from, const char *text)
{
    char m[96];
    snprintf(m, sizeof m, "Chat: <%s> %s", from, text);
    char *nl = strchr(m, '\n');
    if (nl)
        *nl = 0;
    m[utf8_fold(m, strlen(m))] = 0;
    app_status(m);
    if (cfg_get_int("chat_beep", 1))
        sys_beep(1760, 60);
}

/* ---------- IRC: messages from the server ---------- */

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
        if (*f[i] && irc_find(f[i]) < 0) {
            int b = irc_buf(f[i]);
            if (!bufs[b].status)
                bufs[b].wanted = true;
        }
    }
    for (int i = 0; i < nbufs; i++)
        if (bufs[i].net == N_IRC && !bufs[i].status && bufs[i].wanted && is_channel(bufs[i].name))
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
        b = notice && !is_channel(target) ? srv() : irc_buf(target);   /* from the server */
    else
        b = to_me ? (notice ? irc_here() : irc_buf(m->nick)) : irc_buf(target);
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
            log_add(srv(), R_INFO, "-- the server does not offer sign-in (SASL)");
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
        log_add(srv(), R_INFO, "-- signed in");
        send_line("CAP END");
    } else if (num == 904 || num == 905 || num == 902) {
        log_add(srv(), R_INFO, "-- sign-in failed: check the account and password (Chat, F9)");
        send_line("CAP END");
    } else if (num == 1) {
        cstate = C_ONLINE;
        if (m.np)
            str_copy(mynick, m.p[0], sizeof mynick);
        log_add(srv(), R_INFO, "-- %s", last(&m));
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
        log_add(irc_here(), R_INFO, "-- that nickname is taken");
    } else if (!strcmp(m.cmd, "JOIN") && m.np) {
        int b = irc_buf(m.p[0]);
        if (str_iequal(m.nick, mynick)) {
            bufs[b].joined = bufs[b].wanted = !bufs[b].status;
            log_add(b, R_INFO, "-- you joined %s", m.p[0]);
        } else if (!quiet)
            log_add(b, R_INFO, "-- %s joined", m.nick);
    } else if ((!strcmp(m.cmd, "PART") || !strcmp(m.cmd, "KICK")) && m.np) {
        int b = irc_find(m.p[0]);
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
            log_add(irc_here(), R_INFO, "-- you are now %s", mynick);
        }
        int q = irc_find(m.nick);
        if (q >= 0)
            str_copy(bufs[q].name, m.p[0], sizeof bufs[q].name);
    } else if (!strcmp(m.cmd, "PRIVMSG"))
        on_privmsg(&m, false);
    else if (!strcmp(m.cmd, "NOTICE"))
        on_privmsg(&m, true);
    else if (!strcmp(m.cmd, "TOPIC") && m.np >= 2)
        log_add(irc_buf(m.p[0]), R_INFO, "-- %s set the topic: %s", m.nick, m.p[1]);
    else if (num == 332 && m.np >= 3)
        log_add(irc_buf(m.p[1]), R_INFO, "-- topic: %s", m.p[2]);
    else if (num == 353 && m.np >= 4)
        log_add(irc_buf(m.p[2]), R_INFO, "-- here: %s", m.p[3]);
    else if (!strcmp(m.cmd, "ERROR"))
        log_add(srv(), R_INFO, "-- %s", last(&m));
    else if (num == 366 || num == 333 || num == 4 || num == 5 || num == 376 || num == 375)
        ;                                       /* end of names, topic set-by, server details, MOTD frame */
    else if (num >= 400 && num < 600)
        log_add(irc_here(), R_INFO, "-- %s", last(&m));
    else if (num > 0)
        log_add(srv(), R_INFO, "%s", last(&m));
    else if (!strcmp(m.cmd, "QUIT") || !strcmp(m.cmd, "MODE"))
        ;
    else
        log_add(srv(), R_INFO, "%s %s", m.cmd, last(&m));
}

static void irc_poll(void)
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

/* ---------- Matrix: events from matrix.c ---------- */

static void my_local(char *out, size_t n)
{
    const char *u = mx_user();
    if (*u == '@')
        u++;
    size_t l = strcspn(u, ":");
    if (l >= n)
        l = n - 1;
    memcpy(out, u, l);
    out[l] = 0;
}

static uint32_t hash_str(uint32_t h, const char *s)
{
    while (*s)
        h = (h ^ (uint8_t)*s++) * 16777619u;
    return h;
}

/* body (UTF-8) as one record per line, long lines in pieces; the first carries head ("<ada> ") */
static void log_text(int b, int kind, const char *head, const char *body)
{
    int lines = 0;
    const char *p = body;
    while (*p || !lines) {
        size_t n = strcspn(p, "\n");
        if (n > PIECE) {                        /* at a character boundary */
            n = PIECE;
            while (n && ((uint8_t)p[n] & 0xC0) == 0x80)
                n--;
        }
        if (lines == 12) {
            int more = 0;
            for (const char *q = p; *q; q++)
                more += *q == '\n';
            log_bare = true;
            log_add(b, kind, "(%d more line%s)", more + 1, more ? "s" : "");
            break;
        }
        log_bare = lines > 0;
        log_add(b, kind, "%s%.*s", lines ? "" : head, (int)n, p);
        lines++;
        p += n;
        if (*p == '\n')
            p++;
        if (!*p)
            break;
    }
    log_bare = false;
}

static void ev_message(const char *room, const char *sender, const char *body, mx_kind_t kind, bool mine, bool backlog,
                       int64_t ts, bool late)
{
    int b = mx_buf(room);
    bool overflow = bufs[b].status;             /* more rooms than windows */
    if (overflow && backlog)
        return;                                 /* old news from a room without a window */
    uint32_t h = hash_str(hash_str(2166136261u, sender), body);
    if (!overflow && ts && !late) {             /* a sync that is repeated after a broken connection */
        if (ts < bufs[b].last_ts || (ts == bufs[b].last_ts && h == bufs[b].last_hash))
            return;
        bufs[b].last_ts = ts;
        bufs[b].last_hash = h;
    }
    char me[40];
    my_local(me, sizeof me);
    bool mention = !mine && !backlog && kind != MX_ENCRYPTED && (bufs[b].direct || (*me && str_istr(body, me)));
    int k = mine ? R_MINE : mention ? R_MENTION : kind == MX_EMOTE ? R_ACTION : R_MSG;
    char head[MX_ID_MAX + 60];
    char where[64] = "";
    if (overflow)
        snprintf(where, sizeof where, "[%.40s] ", room);
    log_quiet = backlog;
    if (ts > 0) {
        time_t utc = (time_t)(ts / 1000);
        log_at = utc + (time_t)tz_local_offset(utc) * 60;
    }
    switch (kind) {
    case MX_ENCRYPTED:                          /* body says why it cannot be read */
        log_add(b, R_INFO, "%s<%s> %s", where, sender, body);
        break;
    case MX_EMOTE:
        snprintf(head, sizeof head, "%s* %s ", where, sender);
        log_text(b, k, head, body);
        break;
    case MX_NOTICE:
        snprintf(head, sizeof head, "%s-%s- ", where, sender);
        log_text(b, k, head, body);
        break;
    default:
        snprintf(head, sizeof head, "%s<%s> ", where, sender);
        log_text(b, k, head, body);
        break;
    }
    log_quiet = false;
    log_at = 0;
    if (mention && (!in_front || b != cur))
        notify(sender, body);
}

static void ev_room(const char *room, const char *name, int members, bool encrypted)
{
    int b = mx_buf(room);
    if (bufs[b].status)
        return;
    if (*name)
        str_copy(bufs[b].name, name, sizeof bufs[b].name);
    if (members >= 0)
        bufs[b].direct = members == 2;
    if (encrypted)
        bufs[b].encrypted = true;
    bufs[b].joined = true;
    if (in_front)
        app_redraw();
}

static void ev_left(const char *room)
{
    int b = mx_find(room);
    if (b < 0)
        return;
    int s = status_buf(N_MX);
    log_add(s, R_INFO, "-- you left %s", bufs[b].name);
    bool here = b == cur;
    drop_buf(b);
    if (here)
        select_buf(find_status(N_MX));
    if (in_front)
        app_redraw();
}

static void ev_invited(const char *room, const char *name, const char *by)
{
    for (int i = 0; i < ninvites; i++)
        if (!strcmp(invites[i], room))
            return;
    if (ninvites == (int)COUNT(invites)) {
        memmove(invites[0], invites[1], sizeof invites[0] * (COUNT(invites) - 1));
        ninvites--;
    }
    str_copy(invites[ninvites++], room, sizeof invites[0]);
    int s = status_buf(N_MX);
    if (*by && strcmp(name, by))
        log_add(s, R_MENTION, "-- %s invited you to %s: /accept joins, /decline refuses", by, name);
    else
        log_add(s, R_MENTION, "-- %s invited you to a chat: /accept joins, /decline refuses", *by ? by : name);
    if (!in_front || cur != s)
        notify(*by ? by : "Matrix", "invited you: /accept in the Matrix window");
}

static void ev_opened(const char *room, const char *name)
{
    int b = mx_buf(room);
    if (bufs[b].status)
        return;
    if (*name && !strcmp(bufs[b].name, bufs[b].id)) {   /* until the room's own name arrives */
        str_copy(bufs[b].name, name, sizeof bufs[b].name);
        if (*name == '#')
            bufs[b].name[strcspn(bufs[b].name, ":")] = 0;
    }
    for (int i = 0; i < ninvites; i++)
        if (!strcmp(invites[i], room)) {
            memmove(invites[i], invites[i + 1], sizeof invites[0] * (size_t)(ninvites - i - 1));
            ninvites--;
            break;
        }
    select_buf(b);
}

static void ev_info(const char *room, const char *text)
{
    int b = room ? mx_buf(room) : status_buf(N_MX);
    log_add(b, R_INFO, "%s", text);
}

static void ev_signed_in(const char *user, const char *token, const char *base_url)
{
    cfg_set("mx_user", user);
    cfg_set("mx_token", token);
    cfg_set("mx_server", base_url);
    cfg_save();
}

static void ev_signed_out(const char *why)
{
    cfg_set("mx_token", "");
    cfg_save();
    log_add(status_buf(N_MX), R_INFO, "-- %s; F9 signs in again", why);
}

static const mx_events_t mx_events = {
    .message = ev_message, .room = ev_room, .left = ev_left, .invited = ev_invited, .opened = ev_opened,
    .info = ev_info, .signed_in = ev_signed_in, .signed_out = ev_signed_out,
};

static bool mx_signed_in(void) { return *cfg_get("mx_token", "") != 0; }

static void mx_resume(void)
{
    mx_init(&mx_events);
    mx_quit = false;
    status_buf(N_MX);
    mx_connect(cfg_get("mx_user", ""), cfg_get("mx_token", ""), cfg_get("mx_server", ""));
}

/* ---------- commands ---------- */

static int net_here(void)
{
    if (nbufs)
        return bufs[cur].net;
    return irc_configured() || !mx_signed_in() ? N_IRC : N_MX;
}

static void say(const char *text)
{
    buf_t *b = &bufs[cur];
    if (b->status) {
        log_add(cur, R_INFO, b->net == N_IRC ? "-- this is the IRC window: /join #channel or /msg nick text"
                                             : "-- this is the Matrix window: /join #room:server or /msg @name:server text");
        return;
    }
    if (b->net == N_IRC) {
        if (cstate != C_ONLINE) {
            log_add(cur, R_INFO, "-- not connected");
            return;
        }
        send_line("PRIVMSG %s :%s", b->name, text);
        char u[LINE_MAX];
        cp437_to_utf8(text, strlen(text), u, sizeof u);
        log_add(cur, R_MINE, "<%s> %s", mynick, u);
        return;
    }
    char u[MX_TEXT_MAX], me[40];
    cp437_to_utf8(text, strlen(text), u, sizeof u);
    if (mx_state() != MX_ONLINE && mx_state() != MX_RETRY)
        log_add(cur, R_INFO, "-- not connected");
    else if (!mx_send(b->id, u, false))
        log_add(cur, R_INFO, "-- not sent: still sending the messages before it");
    else {
        char head[48];
        my_local(me, sizeof me);
        snprintf(head, sizeof head, "<%s> ", me);
        log_text(cur, R_MINE, head, u);
    }
}

static const char help[] =
    "CHAT (IRC AND MATRIX)\n\n"
    "Type and press Enter to talk in this window. Esc leaves; Chat stays connected.\n"
    "F2 / Shift+F2  next / previous window     F3  list of windows\n"
    "PgUp / PgDn  scroll back                  Ctrl+W  close this window\n"
    "F9  set up IRC, sign in or out of Matrix, give the Matrix recovery key\n\n"
    "/join #channel (Matrix: #room:server)   /part   /msg nick text (Matrix: @name:server)\n"
    "/me does something   /nick name   /connect   /quit\n"
    "IRC: /topic text   /names   /raw IRC-LINE      Matrix: /accept /decline (invitations)\n"
    "Matrix: encrypted rooms work like any other. Give your recovery key once (F9) to verify this\n"
    "device, so others share room keys with it and older messages come from the key backup.";

static void mx_command(const char *c, char *arg)
{
    buf_t *b = &bufs[cur];
    bool room = nbufs && !b->status && b->net == N_MX;
    bool online = mx_state() == MX_ONLINE || mx_state() == MX_RETRY;
    char u[MX_TEXT_MAX], id[MX_ID_MAX], me[40];
    const char *srvname = strchr(mx_user(), ':');
    my_local(me, sizeof me);
    int here = nbufs ? cur : status_buf(N_MX);
    if (str_iequal(c, "connect") || str_iequal(c, "reconnect")) {
        if (mx_signed_in())
            mx_resume();
        else
            log_add(here, R_INFO, "-- not signed in: F9");
        return;
    }
    if (str_iequal(c, "quit") || str_iequal(c, "disconnect")) {
        mx_disconnect();
        mx_quit = true;
        log_add(here, R_INFO, "-- disconnected (/connect to come back)");
        return;
    }
    if (str_iequal(c, "logout")) {
        mx_logout();
        return;
    }
    if (!online) {
        log_add(here, R_INFO, "-- not connected to Matrix");
        return;
    }
    if (str_iequal(c, "join") || str_iequal(c, "j")) {
        if (!*arg)
            return;
        snprintf(id, sizeof id, "%s%s%s", *arg == '#' || *arg == '!' ? "" : "#", arg,
                 strchr(arg, ':') || !srvname ? "" : srvname);
        if (!mx_join(id))
            log_add(here, R_INFO, "-- busy: try again in a moment");
    } else if (str_iequal(c, "part") || str_iequal(c, "leave")) {
        if (room && !mx_leave(b->id))
            log_add(here, R_INFO, "-- busy: try again in a moment");
    } else if (str_iequal(c, "msg") || str_iequal(c, "query")) {
        char *text = strchr(arg, ' ');
        if (text)
            *text++ = 0;
        if (!*arg)
            return;
        snprintf(id, sizeof id, "%s%s%s", *arg == '@' ? "" : "@", arg, strchr(arg, ':') || !srvname ? "" : srvname);
        /* an existing direct chat with them? */
        char lp[40];
        str_copy(lp, id + 1, sizeof lp);
        lp[strcspn(lp, ":")] = 0;
        for (int i = 0; i < nbufs; i++)
            if (bufs[i].net == N_MX && bufs[i].direct && str_iequal(bufs[i].name, lp)) {
                select_buf(i);
                if (text && *text)
                    say(text);
                return;
            }
        cp437_to_utf8(text ? text : "", text ? strlen(text) : 0, u, sizeof u);
        if (!mx_dm(id, u))
            log_add(here, R_INFO, "-- busy: try again in a moment");
        else
            log_add(here, R_INFO, "-- starting a chat with %s", id);
    } else if (str_iequal(c, "me")) {
        if (!room || !*arg)
            return;
        cp437_to_utf8(arg, strlen(arg), u, sizeof u);
        if (mx_send(b->id, u, true)) {
            char head[48];
            snprintf(head, sizeof head, "* %s ", me);
            log_text(cur, R_MINE, head, u);
        } else
            log_add(cur, R_INFO, "-- not sent: still sending the messages before it");
    } else if (str_iequal(c, "nick")) {
        if (*arg) {
            cp437_to_utf8(arg, strlen(arg), u, sizeof u);
            mx_set_name(u);
        }
    } else if (str_iequal(c, "accept") || str_iequal(c, "decline")) {
        if (!ninvites) {
            log_add(here, R_INFO, "-- no invitations");
            return;
        }
        bool yes = str_iequal(c, "accept");
        if (yes ? mx_join(invites[ninvites - 1]) : mx_leave(invites[ninvites - 1])) {
            if (!yes)
                log_add(here, R_INFO, "-- invitation declined");
            ninvites--;
        }
    } else
        log_add(here, R_INFO, "-- /%s is for IRC; F1 lists the commands", c);
}

static void command(char *c)
{
    char *arg = strchr(c, ' ');
    if (arg) {
        *arg++ = 0;
        while (*arg == ' ')
            arg++;
    } else
        arg = c + strlen(c);
    if (str_iequal(c, "help")) {
        ui_message(help);
        return;
    }
    if (str_iequal(c, "close")) {
        buf_t *b = &bufs[cur];
        if (!nbufs || b->status)
            return;
        if (b->net == N_IRC) {
            if (is_channel(b->name) && b->joined && cstate == C_ONLINE)
                send_line("PART %s", b->name);
            drop_buf(cur);
        } else {
            b->hidden = true;                   /* still a member: /part leaves the room */
            step_buf(-1);
        }
        app_redraw();
        return;
    }
    if (net_here() == N_MX) {
        mx_command(c, arg);
        return;
    }
    bool online = cstate == C_ONLINE;
    bool chan = nbufs && !bufs[cur].status && bufs[cur].net == N_IRC;
    if (str_iequal(c, "join") || str_iequal(c, "j")) {
        if (!*arg)
            return;
        char ch[48];
        snprintf(ch, sizeof ch, "%s%s", is_channel(arg) ? "" : "#", arg);
        int b = irc_buf(ch);
        if (!bufs[b].status)
            bufs[b].wanted = true;
        select_buf(b);
        if (online)
            send_line("JOIN %s", ch);
    } else if (str_iequal(c, "part") || str_iequal(c, "leave")) {
        if (chan && is_channel(bufs[cur].name) && online)
            send_line("PART %s :%s", bufs[cur].name, *arg ? arg : "Bye");
    } else if (str_iequal(c, "msg") || str_iequal(c, "query")) {
        char *text = strchr(arg, ' ');
        if (text)
            *text++ = 0;
        if (!*arg)
            return;
        int b = irc_buf(arg);
        select_buf(b);
        if (text && *text)
            say(text);
    } else if (str_iequal(c, "me")) {
        if (chan && online) {
            send_line("PRIVMSG %s :\x01" "ACTION %s\x01", bufs[cur].name, arg);
            char u[LINE_MAX];
            cp437_to_utf8(arg, strlen(arg), u, sizeof u);
            log_add(cur, R_MINE, "* %s %s", mynick, u);
        }
    } else if (str_iequal(c, "nick")) {
        if (*arg) {
            cfg_set("chat_nick", arg);
            cfg_save();
            if (online)
                send_line("NICK %s", arg);
        }
    } else if (str_iequal(c, "topic")) {
        if (chan && online)
            send_line(*arg ? "TOPIC %s :%s" : "TOPIC %s%s", bufs[cur].name, arg);
    } else if (str_iequal(c, "names")) {
        if (chan && online)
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
        if (!irc_configured()) {
            log_add(srv(), R_INFO, "-- IRC is not set up: F9");
            return;
        }
        if (cstate != C_OFF) {
            quitting = true;
            disconnected("");
        }
        connect_now();
    } else if (str_iequal(c, "raw") || str_iequal(c, "quote")) {
        if (online && *arg)
            send_line("%s", arg);
    } else if (str_iequal(c, "accept") || str_iequal(c, "decline") || str_iequal(c, "logout"))
        log_add(irc_here(), R_INFO, "-- /%s is for Matrix: use it in a Matrix window", c);
    else
        log_add(irc_here(), R_INFO, "-- unknown command /%s (F1 lists them)", c);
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

/* Matrix sign-in: the ID, then the password or access token, then the server (usually found) */
static bool mx_by_token;
static int mx_step;
static char mx_id[MX_ID_MAX], mx_secret[300];

static void mx_setup_next(void);

static void mx_setup_cb(const char *text, void *ctx)
{
    (void)ctx;
    if (!text) {
        mx_step = 0;
        memset(mx_secret, 0, sizeof mx_secret);
        return;
    }
    if (mx_step == 1)
        str_copy(mx_id, text, sizeof mx_id);
    else if (mx_step == 2)
        cp437_to_utf8(text, strlen(text), mx_secret, sizeof mx_secret);
    else if (mx_step == 3) {
        char hs[160];
        str_copy(hs, text, sizeof hs);
        str_trim(hs);
        mx_step = 0;
        mx_init(&mx_events);
        mx_quit = false;
        select_buf(status_buf(N_MX));
        if (mx_by_token)
            mx_login_token(mx_secret, *hs ? hs : mx_id);
        else
            mx_login(mx_id, mx_secret, hs);
        memset(mx_secret, 0, sizeof mx_secret);
        app_redraw();
        return;
    }
    mx_setup_next();
}

static void mx_setup_next(void)
{
    switch (mx_step++) {
    case 0: ui_prompt("Matrix ID (like @name:matrix.org)", cfg_get("mx_user", ""), mx_setup_cb, NULL); break;
    case 1:
        ui_password(mx_by_token ? "Access token (from another Matrix app's settings)" : "Password", mx_setup_cb, NULL);
        break;
    case 2: ui_prompt("Homeserver (empty: find it from the ID)", "", mx_setup_cb, NULL); break;
    }
}

static const char *const menu_items[] = {
    "IRC: server, nickname and channels",
    "Matrix: sign in with a password",
    "Matrix: sign in with an access token",
    "Matrix: recovery key (verify this device)",
    "Matrix: sign out of this device",
};

static void recovery_cb(const char *text, void *ctx)
{
    (void)ctx;
    if (!text || !*text)
        return;
    select_buf(status_buf(N_MX));
    if (mx_state() == MX_OFF)
        mx_resume();
    mx_recovery_key(text);
    app_redraw();
}

static void logout_cb(bool yes, void *ctx)
{
    (void)ctx;
    if (yes) {
        if (mx_state() == MX_OFF)
            mx_resume();                        /* the server must hear it, so the session ends there */
        select_buf(status_buf(N_MX));
        mx_logout();
    }
}

static void menu_cb(int i, void *ctx)
{
    (void)ctx;
    switch (i) {
    case 0:
        setup_step = 0;
        setup_next();
        break;
    case 1:
    case 2:
        mx_by_token = i == 2;
        mx_step = 0;
        mx_setup_next();
        break;
    case 3:
        ui_password("Recovery key (from setting up recovery in Element)", recovery_cb, NULL);
        break;
    case 4:
        ui_confirm("Sign this device out of Matrix? Signing in again needs the password, and this device's "
                   "encryption keys are deleted.",
                   logout_cb, NULL);
        break;
    }
}

static void setup_menu(void) { ui_choose("Chat set-up", menu_items, mx_signed_in() ? 5 : 3, 0, menu_cb, NULL); }

/* F3: every window, with its unread count */
static char list_text[MAXBUF][64];
static const char *list_items[MAXBUF];

static void list_cb(int i, void *ctx)
{
    (void)ctx;
    if (i >= 0 && i < nbufs)
        select_buf(i);
}

static void window_list(void)
{
    for (int i = 0; i < nbufs; i++) {
        const buf_t *b = &bufs[i];
        char n[24] = "";
        if (b->unread)
            snprintf(n, sizeof n, "  (%u new%s)", b->unread, b->mention ? ", for you" : "");
        snprintf(list_text[i], sizeof list_text[i], "%-6s %.40s%s%s", b->net == N_IRC ? "IRC" : "Matrix",
                 b->status ? "(network messages)" : b->name, n, b->hidden ? "  (closed)" : "");
        list_items[i] = list_text[i];
    }
    ui_choose("Windows", list_items, nbufs, cur, list_cb, NULL);
}

/* ---------- drawing ---------- */

static uint16_t idx[1024];

static void label(int i, char *t, size_t n)
{
    snprintf(t, n, " %s%s ", bufs[i].name, bufs[i].mention ? "!" : bufs[i].unread ? "*" : "");
}

static void chat_draw(void)
{
    term_clear_app(A_NORMAL);
    int top = term_app_top(), bottom = term_app_bottom();
    /* the window bar, scrolled so the current window shows */
    term_fill(0, top, TERM_COLS, 1, ' ', A_INVERSE);
    char t[64];
    int first = 0;
    for (;;) {
        int w = first ? 1 : 0;
        for (int i = first; i <= cur && i < nbufs; i++)
            if (!bufs[i].hidden || i == cur) {
                label(i, t, sizeof t);
                w += (int)strlen(t);
            }
        if (w <= TERM_COLS - 16 || first >= cur)
            break;
        first++;
    }
    int x = 0;
    if (first)
        x += term_puts(0, top, A_INVERSE, "<");
    for (int i = first; i < nbufs && x < TERM_COLS - 2; i++) {
        if (bufs[i].hidden && i != cur)
            continue;
        label(i, t, sizeof t);
        x += term_putsn(x, top, i == cur ? A_SELECT : A_INVERSE, t, TERM_COLS - x);
    }
    const char *state = "";
    if (nbufs && bufs[cur].net == N_MX)
        state = mx_state() == MX_ONLINE ? (!bufs[cur].encrypted ? "" : mx_verified() ? "encrypted" : "encrypted, not verified")
                : mx_state() == MX_OFF  ? (mx_signed_in() ? "not connected" : "not signed in")
                                        : mx_status();
    else if (nbufs)
        state = cstate == C_ONLINE ? "" : cstate == C_RETRY ? "offline" : cstate == C_OFF ? "not connected" : "connecting";
    if (*state && (int)strlen(state) + 2 < TERM_COLS - x)
        term_puts(TERM_COLS - (int)strlen(state) - 1, top, A_INVERSE, state);
    if (!nbufs) {
        ui_center(top + 6, A_BRIGHT, "C H A T");
        ui_center(top + 9, A_NORMAL, "Talk on IRC (Libera.Chat and other networks) and Matrix.");
        ui_center(top + 11, A_DIM, "Press Enter to set up IRC or sign in to Matrix.");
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
    int w = TERM_COLS - 1;
    int y = bottom - 1 + scroll;                /* the row the next line (going up) lands on */
    for (int k = n - 1; k >= 0 && y >= top + 1; k--) {
        size_t o = idx[k];
        size_t len = (uint8_t)logbuf[o + 2] | (size_t)(uint8_t)logbuf[o + 3] << 8;
        const char *tx = logbuf + o + 4;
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
            memcpy(buf, tx + from, cnt);
            buf[cnt] = 0;
            term_puts(ln ? 6 : 0, y, a, buf);
        }
    }
    if (scroll > 0) {
        char m[40];
        snprintf(m, sizeof m, " %d lines below - PgDn ", scroll);
        term_puts(TERM_COLS - (int)strlen(m), bottom - 1, A_INVERSE, m);
    }
    /* the input line */
    char pfx[56];
    snprintf(pfx, sizeof pfx, "%.40s> ", bufs[cur].status ? "" : bufs[cur].name);
    int pl = term_puts(0, bottom, A_BRIGHT, pfx);
    input_draw(&in, pl, bottom, TERM_COLS - pl, A_NORMAL, !ui_dialog_active());
    app_footer("F1 Help|F2 Next|F3 Windows|PgUp Back|F9 Set up|Ctrl+W Close|Esc Leave");
}

/* ---------- keys ---------- */

static void chat_key(int key)
{
    if (!nbufs) {
        if (key == KEY_ENTER || key == KEY_F9)
            setup_menu();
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
    case KEY_F2: step_buf(1); return;
    case KEY_SHIFT | KEY_F2: step_buf(-1); return;
    case KEY_F3: window_list(); return;
    case KEY_F9: setup_menu(); return;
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

static void chat_poll(void)
{
    irc_poll();
    mx_poll();
}

static void chat_enter(const char *arg)
{
    (void)arg;
    in_front = true;
    if (nbufs) {
        bufs[cur].unread = 0;
        bufs[cur].mention = false;
    }
    if (irc_configured() && cstate == C_OFF && !quitting)
        connect_now();
    if (mx_signed_in() && mx_state() == MX_OFF && !mx_quit)
        mx_resume();
}

static void chat_leave(void)
{
    in_front = false;
    term_cursor(-1, -1);
}

const app_t app_chat = {
    .id = "chat", .title = "Chat", .blurb = "IRC and Matrix: talk on Libera.Chat, matrix.org and others",
    .enter = chat_enter, .leave = chat_leave, .key = chat_key, .draw = chat_draw, .poll = chat_poll,
    .background = true,
};
