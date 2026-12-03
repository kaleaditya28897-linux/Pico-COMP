/* Matrix client for Chat; see matrix.h.
 *
 * Two HTTP/1.1 keep-alive connections to the homeserver: one long-polls /sync (30 s), the other
 * carries the action queue (sign-in, send, join, ...), so a message goes out at once even while a
 * sync is waiting. Responses are parsed as they arrive with the streaming JSON parser; nothing is
 * kept but the fields of the event being read. End-to-end encryption is in matrix_e2e.c: it shares
 * the action connection (matrix_int.h). */
#include "comp/matrix.h"

#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

#include "comp/fetch.h"
#include "comp/json.h"
#include "comp/services.h"
#include "comp/stream.h"
#include "comp/sys.h"
#include "comp/util.h"
#include "matrix_int.h"

#define SYNC_TIMEOUT_MS 30000
#define ACTION_TIMEOUT_MS 30000
#define IDLE_CLOSE_MS 45000                /* servers drop idle keep-alive connections after ~60 s */
#define QMAX 4

static const mx_events_t *E;

/* ---------- a small HTTP/1.1 client over a stream ---------- */

typedef enum { HP_CLOSED, HP_CONNECTING, HP_READY, HP_HEAD, HP_BODY, HP_TRAILER, HP_DONE, HP_FAILED } hphase_t;

typedef struct {
    stream_t *s;
    json_t *j;
    hphase_t ph;
    char host[96];
    int port;
    bool tls;
    int status;
    long left;                      /* body bytes (or bytes of this chunk) still to read */
    bool chunked, until_close, conn_close, need_crlf, got_any, reused, retryable;
    int requests;                   /* sent on this connection */
    uint32_t rx_at, used_at, timeout;
    char err[100];
    char errcode[32];
    char error[120];
} http_t;

static void h_close(http_t *h)
{
    stream_close(h->s);
    h->ph = HP_CLOSED;
}

static void h_target(http_t *h, const char *host, int port, bool tls)
{
    if (strcmp(h->host, host) || h->port != port || h->tls != tls) {
        h_close(h);
        str_copy(h->host, host, sizeof h->host);
        h->port = port;
        h->tls = tls;
    }
}

static void h_fail(http_t *h, const char *why)
{
    h->retryable = h->reused && !h->got_any;   /* a kept-alive connection the server had dropped */
    str_copy(h->err, why, sizeof h->err);
    stream_close(h->s);
    h->ph = HP_FAILED;
}

static void h_connect(http_t *h)
{
    h->requests = 0;
    h->got_any = h->reused = false;
    if (stream_connect(h->s, h->host, h->port, h->tls ? TLS_VERIFY : TLS_NONE))
        h->ph = HP_CONNECTING;
    else
        h_fail(h, stream_error(h->s));
}

static void h_send(http_t *h, const char *req, size_t n, bool over, uint32_t timeout)
{
    h->status = 0;
    h->left = -1;
    h->chunked = h->until_close = h->conn_close = h->need_crlf = h->got_any = false;
    h->errcode[0] = h->error[0] = 0;
    h->reused = h->requests > 0;
    h->requests++;
    h->timeout = timeout;
    h->rx_at = sys_ms();
    json_init(h->j);
    if (over || stream_write(h->s, req, n) < 0) {
        h_fail(h, "the request is too long");
        return;
    }
    h->ph = HP_HEAD;
}

/* the response has been handled: keep the connection for the next request, or close it */
static void h_finish(http_t *h)
{
    h->used_at = sys_ms();
    if (h->conn_close || stream_state(h->s) != STREAM_OPEN)
        h_close(h);
    else
        h->ph = HP_READY;
}

static void h_header(http_t *h, char *line)
{
    if (!h->status) {
        const char *sp = strchr(line, ' ');
        h->status = sp ? atoi(sp + 1) : 0;
        if (!h->status)
            h_fail(h, "the server's answer is not HTTP");
        return;
    }
    if (!*line) {                               /* end of the headers */
        if (h->status < 200) {                  /* 100 Continue: the real answer follows */
            h->status = 0;
            return;
        }
        if (h->status == 204 || h->status == 304 || (!h->chunked && h->left == 0)) {
            h->ph = HP_DONE;
            return;
        }
        if (!h->chunked && h->left < 0)
            h->until_close = h->conn_close = true;
        h->ph = HP_BODY;
        if (h->chunked)
            h->left = 0;
        return;
    }
    const char *v = strchr(line, ':');
    if (!v)
        return;
    v++;
    while (*v == ' ')
        v++;
    if (!strncasecmp(line, "content-length:", 15))
        h->left = atol(v);
    else if (!strncasecmp(line, "transfer-encoding:", 18) && str_istr(v, "chunked"))
        h->chunked = true;
    else if (!strncasecmp(line, "connection:", 11) && str_istr(v, "close"))
        h->conn_close = true;
}

static void h_poll(http_t *h)
{
    if (h->ph == HP_CLOSED || h->ph == HP_DONE || h->ph == HP_FAILED)
        return;
    stream_poll(h->s);
    stream_state_t ss = stream_state(h->s);
    if (ss == STREAM_ERROR) {
        h_fail(h, stream_error(h->s));
        return;
    }
    if (h->ph == HP_CONNECTING) {
        if (ss == STREAM_OPEN) {
            h->ph = HP_READY;
            h->used_at = sys_ms();
        } else if (ss == STREAM_CLOSED)
            h_fail(h, "the server closed the connection");
        return;
    }
    if (h->ph == HP_READY) {
        if (ss == STREAM_CLOSED)
            h_close(h);                         /* the server let an idle connection go */
        return;
    }
    char line[512];
    for (int guard = 0; guard < 64; guard++) {
        if (h->ph == HP_HEAD || h->ph == HP_TRAILER) {
            int n = stream_gets(h->s, line, sizeof line);
            if (n < 0)
                break;
            h->got_any = true;
            h->rx_at = sys_ms();
            if (h->ph == HP_TRAILER) {
                if (!n)
                    h->ph = HP_DONE;
                continue;
            }
            h_header(h, line);
            if (h->ph != HP_HEAD)
                continue;
            continue;
        }
        if (h->ph != HP_BODY)
            break;
        if (h->chunked && h->left <= 0) {
            int n = stream_gets(h->s, line, sizeof line);
            if (n < 0)
                break;
            h->rx_at = sys_ms();
            if (h->need_crlf) {                 /* the CRLF after a chunk's data */
                h->need_crlf = false;
                if (!n)
                    continue;
            }
            h->left = strtol(line, NULL, 16);
            if (h->left <= 0)
                h->ph = HP_TRAILER;
            continue;
        }
        size_t want = sizeof line;
        if (!h->until_close && (size_t)h->left < want)
            want = (size_t)h->left;
        int r = stream_read(h->s, line, want);
        if (r <= 0)
            break;
        h->rx_at = sys_ms();
        json_feed(h->j, line, (size_t)r);
        if (!h->until_close) {
            h->left -= r;
            if (h->left <= 0) {
                if (h->chunked)
                    h->need_crlf = true;
                else
                    h->ph = HP_DONE;
            }
        }
    }
    if (h->ph == HP_DONE)
        return;
    if (stream_state(h->s) == STREAM_CLOSED) {
        if (h->ph == HP_BODY && h->until_close)
            h->ph = HP_DONE;
        else
            h_fail(h, h->got_any ? "the connection broke off" : "the server closed the connection");
    } else if (sys_ms() - h->rx_at > h->timeout)
        h_fail(h, "the server did not answer");
}

/* errcode / error at the top of any answer */
static bool top_error(json_t *j, const char *val)
{
    http_t *h = j->ctx;
    if (j->depth != 1)
        return false;
    if (!strcmp(json_key(j, 0), "errcode"))
        str_copy(h->errcode, val, sizeof h->errcode);
    else if (!strcmp(json_key(j, 0), "error"))
        str_copy(h->error, val, sizeof h->error);
    else
        return false;
    return true;
}

static void h_why(const http_t *h, char *out, size_t n)
{
    if (h->ph == HP_FAILED)
        snprintf(out, n, "%s", h->err);
    else if (*h->error)
        snprintf(out, n, "%s", h->error);
    else
        snprintf(out, n, "the server answered %d", h->status);
}

/* ---------- state ---------- */

static _Alignas(8) unsigned char sync_mem[STREAM_SIZE], act_mem[STREAM_SIZE];
static json_t sync_json, act_json;
static char sync_val[4096];             /* encrypted events: their ciphertext is one long value */
static char act_val[1200];
static http_t hs = {.s = (stream_t *)sync_mem, .j = &sync_json};
static http_t ha = {.s = (stream_t *)act_mem, .j = &act_json};

static mx_state_t st;
static bool cur_e2e;                    /* the request in flight on ha is matrix_e2e.c's */
static int e2e_tries;
static bool syncing;                    /* signed in and the sync loop should run */
static char user[MX_ID_MAX], token[200];
static char base_host[96], base_prefix[64], base_url[160];
static int base_port;
static bool base_tls;
static char since[300], new_since[300];
static bool first_done;                 /* the first sync of this connection is in */
static uint32_t retry_at, retry_ms;
static char status_text[64];
static char req[3200];
static bool req_over;                   /* the request did not fit: it is not sent */
static uint32_t txn_base, txn_n;

enum { A_DISCOVER, A_LOGIN, A_WHOAMI, A_SEND, A_JOIN, A_LEAVE, A_DM, A_NAME, A_LOGOUT };

typedef struct {
    uint8_t kind, then, tries;
    bool emote;
    char room[MX_ID_MAX];
    char text[MX_TEXT_MAX];
    char txn[24];
} act_t;

static act_t q[QMAX];
static int qh, qn;
static uint32_t act_wait_until;
static char a_room[MX_ID_MAX], a_user[MX_ID_MAX], a_token[200], a_base[160], a_device[48];
static long a_retry_ms;

mx_state_t mx_state(void) { return st; }
const char *mx_user(void) { return user; }
const char *mx_status(void) { return status_text; }

static void info(const char *room, const char *fmt, ...) __attribute__((format(printf, 2, 3)));
static void info(const char *room, const char *fmt, ...)
{
    char t[240];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(t, sizeof t, fmt, ap);
    va_end(ap);
    if (E && E->info)
        E->info(room, t);
}

static void wipe(void *p, size_t n)
{
    volatile unsigned char *v = p;
    while (n--)
        *v++ = 0;
}

static void clear_queue(void)
{
    wipe(q, sizeof q);
    qh = qn = 0;
}

static bool set_base(const char *url)
{
    url_t *u = (url_t *)req;                    /* req is free whenever this runs */
    _Static_assert(sizeof(url_t) <= sizeof req, "url_t fits in req");
    char clean[160];
    str_copy(clean, url, sizeof clean);
    str_trim(clean);
    if (!strstr(clean, "://")) {
        char t[160];
        snprintf(t, sizeof t, "https://%s", clean);
        str_copy(clean, t, sizeof clean);
    }
    if (!url_parse(clean, u) || (strcmp(u->scheme, "https") && strcmp(u->scheme, "http")))
        return false;
    str_copy(base_host, u->host, sizeof base_host);
    base_port = u->port;
    base_tls = !strcmp(u->scheme, "https");
    char *qm = strchr(u->path, '?');
    if (qm)
        *qm = 0;
    size_t pl = strlen(u->path);
    while (pl && u->path[pl - 1] == '/')
        u->path[--pl] = 0;
    str_copy(base_prefix, u->path, sizeof base_prefix);
    snprintf(base_url, sizeof base_url, "%s://%s:%d%s", u->scheme, base_host, base_port, base_prefix);
    return true;
}

/* the server name of a user ID: @name:server -> server */
static const char *server_of(const char *id)
{
    const char *c = strchr(id, ':');
    return c ? c + 1 : "";
}

static void localpart(const char *id, char *out, size_t n)
{
    if (*id == '@')
        id++;
    size_t l = strcspn(id, ":");
    if (l >= n)
        l = n - 1;
    memcpy(out, id, l);
    out[l] = 0;
}

/* ---------- requests ---------- */

static size_t req_len;

static void r_add(const char *s)
{
    size_t l = strlen(s);
    if (req_len + l < sizeof req) {
        memcpy(req + req_len, s, l);
        req_len += l;
        req[req_len] = 0;
    } else
        req_over = true;
}

static void r_enc(const char *s)
{
    char e[MX_ID_MAX * 3 + 4];
    for (; *s; ) {
        char part[64];
        size_t k = 0;
        while (*s && k < sizeof part - 1)
            part[k++] = *s++;
        part[k] = 0;
        url_encode(part, e, sizeof e);
        r_add(e);
    }
}

/* method path (prefix added); body NULL = none */
static void r_start(const char *method)
{
    req_len = 0;
    req[0] = 0;
    req_over = false;
    r_add(method);
    r_add(" ");
    r_add(base_prefix);
}

static void r_end(http_t *h, const char *body, bool auth)
{
    char t[400];
    bool def = (h->tls && h->port == 443) || (!h->tls && h->port == 80);
    if (def)
        snprintf(t, sizeof t, " HTTP/1.1\r\nHost: %s\r\n", h->host);
    else
        snprintf(t, sizeof t, " HTTP/1.1\r\nHost: %s:%d\r\n", h->host, h->port);
    r_add(t);
    r_add("User-Agent: Pico-COMP\r\nAccept: application/json\r\n");
    if (auth) {
        r_add("Authorization: Bearer ");
        r_add(token);
        r_add("\r\n");
    }
    if (body) {
        snprintf(t, sizeof t, "Content-Type: application/json\r\nContent-Length: %u\r\n\r\n", (unsigned)strlen(body));
        r_add(t);
        r_add(body);
    } else
        r_add("\r\n");
}

/* ---------- /sync ---------- */

/* the event being read */
static struct {
    char type[40], sender[MX_ID_MAX], msgtype[24], state_key[MX_ID_MAX], membership[12];
    char name[64], alias[80], event_id[80], algorithm[48], session_id[48];
    const char *note;                   /* shown after the text (decryption) */
    char body[JSON_VAL_MAX + 8];
    bool body_cut, txn, reply;
    int64_t ts;
} ev;

/* the room being read */
static struct {
    char name[64], alias[80], hero[2][MX_ID_MAX], inviter[MX_ID_MAX];
    int heroes, members;
    bool encrypted, limited;
} rm;

/* 1 joined room's timeline, 2 its state, 3 an invite's state; 0 elsewhere */
static int section(const json_t *j)
{
    if (j->depth < 6 || strcmp(json_key(j, 0), "rooms") || strcmp(json_key(j, 4), "events") || !j->frame[5].array)
        return 0;
    const char *k1 = json_key(j, 1), *k3 = json_key(j, 3);
    if (!strcmp(k1, "join"))
        return !strcmp(k3, "timeline") ? 1 : !strcmp(k3, "state") ? 2 : 0;
    if (!strcmp(k1, "invite") && !strcmp(k3, "invite_state"))
        return 3;
    return 0;
}

static bool in_room(const json_t *j, const char *which)
{
    return j->depth >= 4 && !strcmp(json_key(j, 0), "rooms") && !strcmp(json_key(j, 1), which);
}

/* to_device, device_lists, device_one_time_keys_count, device_unused_fallback_key_types */
static bool e2e_section(const json_t *j)
{
    if (j->depth < 2)
        return false;
    const char *k = json_key(j, 0);
    return !strcmp(k, "to_device") || !strcmp(k, "device_lists") || !strcmp(k, "device_one_time_keys_count") ||
           !strcmp(k, "device_unused_fallback_key_types");
}

static void sync_open(json_t *j, bool array)
{
    if (e2e_section(j)) {
        e2e_sync_open(j, array);
        return;
    }
    if (j->depth == 4 && in_room(j, "join")) {
        memset(&rm, 0, sizeof rm);
        rm.members = -1;
    } else if (j->depth == 4 && in_room(j, "invite")) {
        memset(&rm, 0, sizeof rm);
    } else if (j->depth == 4 && in_room(j, "leave")) {
        if (E->left)
            E->left(json_key(j, 2));
    } else if (j->depth == 7 && section(j)) {
        memset(&ev, 0, sizeof ev);
        e2e_ciphertext(NULL, 0, false);
    }
}

/* the reply fallback ("> <@a:b> quoted" lines, then a blank line) is dropped */
static const char *strip_reply(const char *b)
{
    const char *p = b;
    while (str_starts(p, "> ") || str_starts(p, ">\n")) {
        const char *nl = strchr(p, '\n');
        if (!nl)
            return b;
        p = nl + 1;
    }
    if (p == b)
        return b;
    if (*p == '\n')
        p++;
    return *p ? p : b;
}

static void room_name(char *out, size_t n)
{
    char a[64], b[64];
    if (*rm.name)
        str_copy(out, rm.name, n);
    else if (*rm.alias) {
        str_copy(out, rm.alias, n);
        char *c = strchr(out, ':');
        if (c)
            *c = 0;
    } else if (rm.heroes) {
        localpart(rm.hero[0], a, sizeof a);
        if (rm.heroes > 1) {
            localpart(rm.hero[1], b, sizeof b);
            snprintf(out, n, "%s, %s", a, b);
        } else
            str_copy(out, a, n);
    } else
        *out = 0;
}

/* ---------- decrypted events ---------- */

static json_t pj;                       /* decrypted plaintext (mxi_inner) */
static char pj_val[1200];
static char pt_room[MX_ID_MAX];

json_t *mxi_inner(void (*on_value)(json_t *, json_type_t, const char *, size_t), void (*on_close)(json_t *, bool))
{
    pj.val = pj_val;
    pj.val_cap = sizeof pj_val;
    pj.on_value = on_value;
    pj.on_open = NULL;
    pj.on_close = on_close;
    pj.ctx = NULL;
    json_init(&pj);
    return &pj;
}

static void set_body(const char *v, size_t n, bool cut)
{
    if (n >= sizeof ev.body - 48) {             /* room for " [...]" and a note */
        n = sizeof ev.body - 49;
        cut = true;
        while (n && ((unsigned char)v[n] & 0xC0) == 0x80)
            n--;                                /* not in the middle of a UTF-8 character */
    }
    memcpy(ev.body, v, n);
    ev.body[n] = 0;
    ev.body_cut = cut;
}

static void plain_value(json_t *j, json_type_t t, const char *v, size_t n)
{
    (void)t;
    const char *k0 = json_key(j, 0);
    if (j->depth == 1) {
        if (!strcmp(k0, "type"))
            str_copy(ev.type, v, sizeof ev.type);
        else if (!strcmp(k0, "room_id"))
            str_copy(pt_room, v, sizeof pt_room);
    } else if (j->depth == 2 && !strcmp(k0, "content")) {
        const char *k = json_key(j, 1);
        if (!strcmp(k, "msgtype"))
            str_copy(ev.msgtype, v, sizeof ev.msgtype);
        else if (!strcmp(k, "body"))
            set_body(v, n, j->val_cut);
    } else if (j->depth == 4 && !strcmp(k0, "content") && !strcmp(json_key(j, 1), "m.relates_to") &&
               !strcmp(json_key(j, 2), "m.in_reply_to"))
        ev.reply = true;
}

/* the decrypted event into ev (type, msgtype, body, reply); false unless it was meant for this room */
static bool parse_plain(const char *room, const uint8_t *plain, size_t n)
{
    ev.type[0] = ev.msgtype[0] = ev.body[0] = pt_room[0] = 0;
    ev.reply = ev.body_cut = false;
    json_t *j = mxi_inner(plain_value, NULL);
    json_feed(j, (const char *)plain, n);
    return json_done(j) && !strcmp(pt_room, room);
}

static void show_message(const char *room, bool late);

void mxi_show_late(const char *room, const char *sender, const char *event_id, int64_t ts, const uint8_t *plain,
                   size_t n, const char *note)
{
    memset(&ev, 0, sizeof ev);
    str_copy(ev.sender, sender, sizeof ev.sender);
    str_copy(ev.event_id, event_id, sizeof ev.event_id);
    ev.ts = ts;
    if (parse_plain(room, plain, n)) {
        ev.note = note;
        show_message(room, true);
    }
    memset(&ev, 0, sizeof ev);
}

static void event_done(json_t *j, int sec)
{
    const char *room = json_key(j, 2);
    if (sec == 3) {
        if (!strcmp(ev.type, "m.room.name"))
            str_copy(rm.name, ev.name, sizeof rm.name);
        else if (!strcmp(ev.type, "m.room.canonical_alias"))
            str_copy(rm.alias, ev.alias, sizeof rm.alias);
        else if (!strcmp(ev.type, "m.room.member") && !strcmp(ev.state_key, user) && !strcmp(ev.membership, "invite"))
            str_copy(rm.inviter, ev.sender, sizeof rm.inviter);
        return;
    }
    if (!strcmp(ev.type, "m.room.name")) {
        str_copy(rm.name, *ev.name ? ev.name : " ", sizeof rm.name);
        if (sec == 1 && first_done && *ev.name) {
            char who[40];
            localpart(ev.sender, who, sizeof who);
            info(room, "-- %s named the room %s", who, ev.name);
        }
        return;
    }
    if (!strcmp(ev.type, "m.room.canonical_alias")) {
        str_copy(rm.alias, ev.alias, sizeof rm.alias);
        return;
    }
    if (!strcmp(ev.type, "m.room.encryption")) {
        rm.encrypted = true;
        return;
    }
    if (sec != 1)
        return;
    if (!strcmp(ev.type, "m.room.member")) {
        if (first_done)
            e2e_room_changed(room);             /* who should have the room's key changed */
        return;
    }
    bool mine = !strcmp(ev.sender, user);
    if (mine && ev.txn)
        return;                                 /* sent from here: already shown */
    if (!strcmp(ev.type, "m.room.encrypted")) {
        uint8_t *plain = NULL;
        size_t len = 0;
        const char *why;
        int r = e2e_decrypt(room, ev.sender, ev.event_id, ev.ts, ev.algorithm, ev.session_id, &plain, &len, &why);
        if (r != E2E_OK || !parse_plain(room, plain, len)) {
            char who[40];
            localpart(ev.sender, who, sizeof who);
            E->message(room, who, r == E2E_OK ? "[could not read this message]" : why, MX_ENCRYPTED, mine,
                       !first_done, ev.ts, false);
            return;
        }
        ev.note = why;
    }
    show_message(room, false);
}

/* the message in ev (decrypted or not); late: decrypted after newer messages were shown */
static void show_message(const char *room, bool late)
{
    bool mine = !strcmp(ev.sender, user);
    char who[40];
    localpart(ev.sender, who, sizeof who);
    if (strcmp(ev.type, "m.room.message") || !*ev.msgtype)
        return;                                 /* redacted (no content) or not a message */
    mx_kind_t kind = MX_TEXT;
    const char *tag = NULL;
    if (!strcmp(ev.msgtype, "m.emote"))
        kind = MX_EMOTE;
    else if (!strcmp(ev.msgtype, "m.notice"))
        kind = MX_NOTICE;
    else if (!strcmp(ev.msgtype, "m.image"))
        tag = "[image] ";
    else if (!strcmp(ev.msgtype, "m.file"))
        tag = "[file] ";
    else if (!strcmp(ev.msgtype, "m.audio"))
        tag = "[audio] ";
    else if (!strcmp(ev.msgtype, "m.video"))
        tag = "[video] ";
    else if (!strcmp(ev.msgtype, "m.location"))
        tag = "[location] ";
    const char *body = ev.reply ? strip_reply(ev.body) : ev.body;
    char *text = ev.body;                       /* rebuilt in place (body points into it) */
    if (tag) {
        kind = MX_MEDIA;
        size_t tl = strlen(tag), bl = strlen(body);
        if (tl + bl >= sizeof ev.body)
            bl = sizeof ev.body - tl - 1;
        memmove(text + tl, body, bl);
        memcpy(text, tag, tl);
        text[tl + bl] = 0;
    } else if (body != text)
        memmove(text, body, strlen(body) + 1);
    if (ev.body_cut)
        str_cat(text, " [...]", sizeof ev.body);
    if (ev.note) {
        str_cat(text, " ", sizeof ev.body);
        str_cat(text, ev.note, sizeof ev.body);
    }
    E->message(room, who, text, kind, mine, !first_done && !late, ev.ts, late);
}

static void sync_close(json_t *j, bool array)
{
    if (e2e_section(j)) {
        e2e_sync_close(j, array);
        return;
    }
    int sec;
    if (j->depth == 7 && (sec = section(j))) {
        event_done(j, sec);
        return;
    }
    if (j->depth != 4)
        return;
    char name[64];
    if (in_room(j, "join")) {
        room_name(name, sizeof name);
        if (!strcmp(name, " "))
            *name = 0;
        if (rm.encrypted)
            e2e_room_encrypted(json_key(j, 2));
        E->room(json_key(j, 2), name, rm.members, rm.encrypted);
        if (rm.limited && first_done) {
            info(json_key(j, 2), "-- (some messages were skipped)");
            e2e_room_changed(json_key(j, 2));   /* members may have changed in the gap */
        }
    } else if (in_room(j, "invite")) {
        room_name(name, sizeof name);
        char by[40] = "";
        if (*rm.inviter)
            localpart(rm.inviter, by, sizeof by);
        if (E->invited)
            E->invited(json_key(j, 2), *name ? name : by, by);
    }
}

static void sync_value(json_t *j, json_type_t t, const char *v, size_t n)
{
    if (top_error(j, v))
        return;
    if (j->depth == 1 && !strcmp(json_key(j, 0), "next_batch")) {
        str_copy(new_since, v, sizeof new_since);
        return;
    }
    if (e2e_section(j)) {
        e2e_sync_value(j, t, v, n);
        return;
    }
    int sec = section(j);
    if (sec && j->depth == 7) {
        const char *k = json_key(j, 6);
        if (!strcmp(k, "type"))
            str_copy(ev.type, v, sizeof ev.type);
        else if (!strcmp(k, "sender"))
            str_copy(ev.sender, v, sizeof ev.sender);
        else if (!strcmp(k, "state_key"))
            str_copy(ev.state_key, v, sizeof ev.state_key);
        else if (!strcmp(k, "event_id"))
            str_copy(ev.event_id, v, sizeof ev.event_id);
        else if (!strcmp(k, "origin_server_ts") && t == JSON_NUMBER)
            ev.ts = strtoll(v, NULL, 10);
        return;
    }
    if (sec && j->depth == 8) {
        const char *k6 = json_key(j, 6), *k = json_key(j, 7);
        if (!strcmp(k6, "unsigned") && !strcmp(k, "transaction_id"))
            ev.txn = true;
        if (strcmp(k6, "content"))
            return;
        if (!strcmp(k, "msgtype"))
            str_copy(ev.msgtype, v, sizeof ev.msgtype);
        else if (!strcmp(k, "body"))
            set_body(v, n, j->val_cut);
        else if (!strcmp(k, "algorithm"))
            str_copy(ev.algorithm, v, sizeof ev.algorithm);
        else if (!strcmp(k, "session_id"))
            str_copy(ev.session_id, v, sizeof ev.session_id);
        else if (!strcmp(k, "ciphertext") && t == JSON_STRING)
            e2e_ciphertext(v, n, j->val_cut);
        else if (!strcmp(k, "name"))
            str_copy(ev.name, v, sizeof ev.name);
        else if (!strcmp(k, "alias"))
            str_copy(ev.alias, v, sizeof ev.alias);
        else if (!strcmp(k, "membership"))
            str_copy(ev.membership, v, sizeof ev.membership);
        return;
    }
    if (sec && j->depth == 10 && !strcmp(json_key(j, 6), "content") && !strcmp(json_key(j, 7), "m.relates_to") &&
        !strcmp(json_key(j, 8), "m.in_reply_to")) {
        ev.reply = true;
        return;
    }
    if (!in_room(j, "join"))
        return;
    if (j->depth == 5 && !strcmp(json_key(j, 3), "summary") && !strcmp(json_key(j, 4), "m.joined_member_count"))
        rm.members = atoi(v);
    else if (j->depth == 6 && !strcmp(json_key(j, 3), "summary") && !strcmp(json_key(j, 4), "m.heroes") &&
             j->frame[5].array && rm.heroes < 2)
        str_copy(rm.hero[rm.heroes++], v, sizeof rm.hero[0]);
    else if (j->depth == 5 && !strcmp(json_key(j, 3), "timeline") && !strcmp(json_key(j, 4), "limited"))
        rm.limited = t == JSON_TRUE;
}

static const char filter[] =
    "{\"room\":{\"timeline\":{\"limit\":8,\"types\":[\"m.room.message\",\"m.room.encrypted\",\"m.room.name\","
    "\"m.room.canonical_alias\",\"m.room.encryption\",\"m.room.member\"]},\"state\":{\"lazy_load_members\":true,\"types\":"
    "[\"m.room.name\",\"m.room.canonical_alias\",\"m.room.encryption\"]},\"ephemeral\":{\"not_types\":[\"*\"]},"
    "\"account_data\":{\"not_types\":[\"*\"]}},\"presence\":{\"not_types\":[\"*\"]},\"account_data\":"
    "{\"not_types\":[\"*\"]}}";

static void sync_request(void)
{
    char t[24];
    r_start("GET");
    r_add("/_matrix/client/v3/sync?filter=");
    r_enc(filter);
    snprintf(t, sizeof t, "&timeout=%d", first_done ? SYNC_TIMEOUT_MS : 0);
    r_add(t);
    if (*since) {
        r_add("&since=");
        r_enc(since);
    }
    r_end(&hs, NULL, true);
    new_since[0] = 0;
    h_send(&hs, req, req_len, req_over, SYNC_TIMEOUT_MS + 30000);
}

static void signed_out(const char *why)
{
    e2e_forget();                               /* this device's keys are no use any more */
    cur_e2e = false;
    syncing = false;
    st = MX_OFF;
    h_close(&hs);
    h_close(&ha);
    clear_queue();
    wipe(token, sizeof token);
    net_need(NET_MATRIX, false);
    str_copy(status_text, "signed out", sizeof status_text);
    if (E->signed_out)
        E->signed_out(why);
}

static void sync_failed(const char *why)
{
    h_close(&hs);
    retry_ms = retry_ms ? (retry_ms * 2 > 60000 ? 60000 : retry_ms * 2) : 2000;
    retry_at = sys_ms() + retry_ms;
    if (st != MX_RETRY)
        info(NULL, "-- offline: %s; trying again", why);
    str_copy(status_text, "offline", sizeof status_text);
    st = MX_RETRY;
}

static void sync_step(void)
{
    if (!syncing)
        return;
    if (st == MX_RETRY && (int32_t)(sys_ms() - retry_at) < 0)
        return;
    h_poll(&hs);
    switch (hs.ph) {
    case HP_CLOSED:
        h_target(&hs, base_host, base_port, base_tls);
        h_connect(&hs);
        break;
    case HP_READY:
        sync_request();
        break;
    case HP_DONE: {
        char why[120];
        h_why(&hs, why, sizeof why);
        if (hs.status == 401) {
            signed_out(*hs.error ? hs.error : "the server signed this device out");
            return;
        }
        if (hs.status != 200 || !json_done(hs.j) || !*new_since) {
            if (hs.status == 200)
                str_copy(why, "the server's answer was cut short", sizeof why);
            sync_failed(why);
            return;
        }
        str_copy(since, new_since, sizeof since);
        if (!first_done || st != MX_ONLINE) {
            if (st == MX_RETRY)
                info(NULL, "-- back online");
            else if (!first_done)
                info(NULL, "-- connected as %s", user);
        }
        first_done = true;
        e2e_sync_done();
        st = MX_ONLINE;
        retry_ms = 0;
        status_text[0] = 0;
        h_finish(&hs);
        break;
    }
    case HP_FAILED:
        if (hs.retryable) {
            hs.ph = HP_CLOSED;                  /* the kept-alive connection had gone: once more */
            break;
        }
        sync_failed(hs.err);
        break;
    default:
        break;
    }
}

static void start_sync(void)
{
    syncing = true;
    first_done = false;
    since[0] = 0;
    retry_ms = 0;
    st = MX_CONNECTING;
    str_copy(status_text, "connecting", sizeof status_text);
    h_close(&hs);
    net_need(NET_MATRIX, true);
}

/* ---------- actions ---------- */

static act_t *push(int kind, const char *room, const char *text)
{
    if (qn == QMAX)
        return NULL;
    act_t *a = &q[(qh + qn++) % QMAX];
    memset(a, 0, sizeof *a);
    a->kind = (uint8_t)kind;
    str_copy(a->room, room ? room : "", sizeof a->room);
    str_copy(a->text, text ? text : "", sizeof a->text);
    snprintf(a->txn, sizeof a->txn, "pc%08lx.%lu", (unsigned long)txn_base, (unsigned long)++txn_n);
    return a;
}

static void pop(void)
{
    wipe(&q[qh], sizeof q[qh]);
    qh = (qh + 1) % QMAX;
    qn--;
}

static void act_value(json_t *j, json_type_t t, const char *v, size_t n)
{
    (void)n;
    if (top_error(j, v))
        return;
    if (j->depth == 1) {
        const char *k = json_key(j, 0);
        if (!strcmp(k, "room_id"))
            str_copy(a_room, v, sizeof a_room);
        else if (!strcmp(k, "user_id"))
            str_copy(a_user, v, sizeof a_user);
        else if (!strcmp(k, "access_token"))
            str_copy(a_token, v, sizeof a_token);
        else if (!strcmp(k, "device_id"))
            str_copy(a_device, v, sizeof a_device);
        else if (!strcmp(k, "retry_after_ms") && t == JSON_NUMBER)
            a_retry_ms = atol(v);
    } else if (j->depth == 2 && !strcmp(json_key(j, 0), "m.homeserver") && !strcmp(json_key(j, 1), "base_url"))
        str_copy(a_base, v, sizeof a_base);
}

/* builds and sends the request for a; false if there is nothing to send (it said why) */
static bool act_request(act_t *a)
{
    char body[MX_TEXT_MAX * 2 + 200], q1[MX_TEXT_MAX * 2 + 8], q2[MX_TEXT_MAX + 8];
    a_room[0] = a_user[0] = a_token[0] = a_base[0] = a_device[0] = 0;
    a_retry_ms = 0;
    switch (a->kind) {
    case A_DISCOVER:
        req_len = 0;
        req_over = false;
        r_add("GET /.well-known/matrix/client");
        r_end(&ha, NULL, false);
        break;
    case A_LOGIN: {
        char lp[MX_ID_MAX];
        str_copy(lp, a->room, sizeof lp);
        if (!json_quote(lp, q2, sizeof q2) || !json_quote(a->text, q1, sizeof q1)) {
            q1[0] = 0;
            break;
        }
        snprintf(body, sizeof body,
                 "{\"type\":\"m.login.password\",\"identifier\":{\"type\":\"m.id.user\",\"user\":%s},"
                 "\"password\":%s,\"initial_device_display_name\":\"Pico-COMP\"}", q2, q1);
        r_start("POST");
        r_add("/_matrix/client/v3/login");
        r_end(&ha, body, false);
        wipe(body, sizeof body);
        wipe(q1, sizeof q1);
        break;
    }
    case A_WHOAMI:
        r_start("GET");
        r_add("/_matrix/client/v3/account/whoami");
        r_end(&ha, NULL, true);
        break;
    case A_SEND: {
        json_quote(a->text, q1, sizeof q1);
        snprintf(body, sizeof body, "{\"msgtype\":\"%s\",\"body\":%s}", a->emote ? "m.emote" : "m.text", q1);
        bool enc = e2e_is_encrypted(a->room);
        const char *content = enc ? e2e_encrypt(a->room, "m.room.message", body) : body;
        if (!content)
            return false;
        r_start("PUT");
        r_add("/_matrix/client/v3/rooms/");
        r_enc(a->room);
        r_add(enc ? "/send/m.room.encrypted/" : "/send/m.room.message/");
        r_enc(a->txn);
        r_end(&ha, content, true);
        break;
    }
    case A_JOIN:
        r_start("POST");
        r_add("/_matrix/client/v3/join/");
        r_enc(a->room);
        r_end(&ha, "{}", true);
        break;
    case A_LEAVE:
        r_start("POST");
        r_add("/_matrix/client/v3/rooms/");
        r_enc(a->room);
        r_add("/leave");
        r_end(&ha, "{}", true);
        break;
    case A_DM:
        json_quote(a->room, q2, sizeof q2);
        snprintf(body, sizeof body,
                 "{\"preset\":\"trusted_private_chat\",\"is_direct\":true,\"invite\":[%s],\"initial_state\":"
                 "[{\"type\":\"m.room.encryption\",\"state_key\":\"\",\"content\":{\"algorithm\":"
                 "\"m.megolm.v1.aes-sha2\"}}]}",
                 q2);
        r_start("POST");
        r_add("/_matrix/client/v3/createRoom");
        r_end(&ha, body, true);
        break;
    case A_NAME:
        json_quote(a->text, q1, sizeof q1);
        snprintf(body, sizeof body, "{\"displayname\":%s}", q1);
        r_start("PUT");
        r_add("/_matrix/client/v3/profile/");
        r_enc(user);
        r_add("/displayname");
        r_end(&ha, body, true);
        break;
    case A_LOGOUT:
        r_start("POST");
        r_add("/_matrix/client/v3/logout");
        r_end(&ha, "{}", true);
        break;
    }
    ha.j->on_value = act_value;
    ha.j->on_open = ha.j->on_close = NULL;
    h_send(&ha, req, req_len, req_over, ACTION_TIMEOUT_MS);
    wipe(req, sizeof req);
    return true;
}

static void signed_in_now(const char *device)
{
    info(NULL, "-- signed in as %s", user);
    e2e_start(user, device);
    if (E->signed_in)
        E->signed_in(user, token, base_url);
    start_sync();
}

/* the answer to the action in front; false keeps it queued (it goes again) */
static bool act_done(act_t *a)
{
    int s = ha.status;
    char why[120];
    h_why(&ha, why, sizeof why);
    if (ha.ph == HP_FAILED)
        s = 0;
    if (s == 401 && a->kind != A_LOGIN && a->kind != A_DISCOVER) {
        if (a->kind == A_WHOAMI) {
            info(NULL, "-- that access token was not accepted");
            st = MX_OFF;
            str_copy(status_text, "not signed in", sizeof status_text);
            net_need(NET_MATRIX, false);
            wipe(token, sizeof token);
        } else
            signed_out(*ha.error ? ha.error : "the server signed this device out");
        return true;
    }
    if (s == 429 && a->tries < 5) {
        a->tries++;
        act_wait_until = sys_ms() + (uint32_t)(a_retry_ms > 0 && a_retry_ms < 30000 ? a_retry_ms : 3000);
        return false;
    }
    switch (a->kind) {
    case A_DISCOVER:
        if (s == 200 && *a_base && set_base(a_base))
            ;
        else if (!set_base(server_of(a->room))) {
            info(NULL, "-- sign-in failed: \"%s\" is not a Matrix ID like @name:matrix.org", a->room);
            st = MX_OFF;
            return true;
        }
        a->kind = a->then;                      /* on to the sign-in itself, same queue slot */
        a->tries = 0;
        h_close(&ha);
        return false;
    case A_LOGIN:
        wipe(a->text, sizeof a->text);
        if (s == 200 && *a_token && *a_user) {
            str_copy(user, a_user, sizeof user);
            str_copy(token, a_token, sizeof token);
            wipe(a_token, sizeof a_token);
            signed_in_now(a_device);
        } else {
            if (s == 403 || s == 400)
                info(NULL, "-- sign-in failed: %s", *ha.error ? ha.error : "wrong ID or password");
            else
                info(NULL, "-- sign-in failed: %s", why);
            if (!strcmp(ha.errcode, "M_UNKNOWN") || s == 404)
                info(NULL, "-- if this server only allows sign-in in a browser, use F9 > access token");
            st = MX_OFF;
            str_copy(status_text, "not signed in", sizeof status_text);
            net_need(NET_MATRIX, false);
        }
        return true;
    case A_WHOAMI:
        if (s == 200 && *a_user) {
            str_copy(user, a_user, sizeof user);
            signed_in_now(a_device);
        } else {
            info(NULL, "-- sign-in failed: %s", why);
            st = MX_OFF;
            str_copy(status_text, "not signed in", sizeof status_text);
            net_need(NET_MATRIX, false);
        }
        return true;
    case A_SEND:
        if (s != 200)
            info(a->room, "-- not sent: %s", why);
        return true;
    case A_JOIN:
        if (s == 200 && *a_room) {
            if (E->opened)
                E->opened(a_room, a->room);
        } else
            info(NULL, "-- could not join %s: %s", a->room, why);
        return true;
    case A_LEAVE:
        if (s != 200)
            info(a->room, "-- could not leave: %s", why);
        return true;
    case A_DM:
        if (s != 200 || !*a_room) {
            info(NULL, "-- could not start a chat with %s: %s", a->room, why);
            return true;
        }
        e2e_room_encrypted(a_room);             /* created with encryption on */
        {
            char lp[40];
            localpart(a->room, lp, sizeof lp);
            if (E->opened)
                E->opened(a_room, lp);
        }
        if (*a->text) {                         /* the first message goes to the new room */
            char me[40];
            localpart(user, me, sizeof me);
            E->message(a_room, me, a->text, MX_TEXT, true, false, 0, false);
            str_copy(a->room, a_room, sizeof a->room);
            a->kind = A_SEND;
            a->tries = 0;
            return false;
        }
        return true;
    case A_NAME:
        info(NULL, s == 200 ? "-- display name changed" : "-- could not change the display name: %s", why);
        return true;
    case A_LOGOUT:
        signed_out("signed out");
        return true;
    }
    return true;
}

/* ---------- requests of matrix_e2e.c on the action connection ---------- */

static void act_e2e_value(json_t *j, json_type_t t, const char *v, size_t n)
{
    if (top_error(j, v))
        return;
    if (j->depth == 1 && !strcmp(json_key(j, 0), "retry_after_ms") && t == JSON_NUMBER)
        a_retry_ms = atol(v);
    e2e_value(j, t, v, n);
}

void mxi_start(const char *method) { r_start(method); }
void mxi_add(const char *s) { r_add(s); }
void mxi_add_enc(const char *s) { r_enc(s); }
bool mxi_first_done(void) { return first_done; }

void mxi_send(const char *body)
{
    a_retry_ms = 0;
    ha.j->on_value = act_e2e_value;
    ha.j->on_open = e2e_open;
    ha.j->on_close = e2e_close;
    r_end(&ha, body, true);
    h_send(&ha, req, req_len, req_over, ACTION_TIMEOUT_MS);
    wipe(req, sizeof req);
    cur_e2e = true;
}

void mxi_info(const char *room, const char *fmt, ...)
{
    char t[240];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(t, sizeof t, fmt, ap);
    va_end(ap);
    if (E && E->info)
        E->info(room, t);
}

/* the answer to matrix_e2e.c's request (ha DONE or FAILED) */
static void e2e_answer(void)
{
    cur_e2e = false;
    int s = ha.ph == HP_FAILED ? 0 : ha.status;
    if (ha.ph == HP_FAILED && ha.retryable && e2e_tries < 2) {
        e2e_tries++;
        e2e_done(-1);                           /* the same request again on a new connection */
        ha.ph = HP_CLOSED;
        return;
    }
    if (s == 401) {
        e2e_done(-1);
        signed_out(*ha.error ? ha.error : "the server signed this device out");
        return;
    }
    if (s == 429 && e2e_tries < 5) {
        e2e_tries++;
        e2e_done(-1);
        act_wait_until = sys_ms() + (uint32_t)(a_retry_ms > 0 && a_retry_ms < 30000 ? a_retry_ms : 3000);
    } else {
        e2e_tries = 0;
        e2e_done(s);
    }
    if (ha.ph == HP_DONE)
        h_finish(&ha);
    else
        ha.ph = HP_CLOSED;
}

/* what goes next on the action connection: 1 the action in front, 2 a request of matrix_e2e.c, 0 nothing */
static int act_next(void)
{
    if (qn) {
        act_t *a = &q[qh];
        if (a->kind != A_SEND || !e2e_is_encrypted(a->room))
            return 1;
        switch (e2e_prepare(a->room)) {         /* its key must reach the members' devices first */
        case E2E_READY: return 1;
        case E2E_FAIL: pop(); return 0;
        default: return e2e_wants() ? 2 : 0;
        }
    }
    return e2e_wants() ? 2 : 0;
}

static void act_step(void)
{
    e2e_step();
    if (act_wait_until && (int32_t)(sys_ms() - act_wait_until) < 0)
        return;
    act_wait_until = 0;
    bool idle = ha.ph == HP_CLOSED || ha.ph == HP_READY;
    int what = idle ? act_next() : cur_e2e ? 2 : 1;
    if (!what) {
        if (ha.ph == HP_READY && sys_ms() - ha.used_at > IDLE_CLOSE_MS)
            h_close(&ha);
        h_poll(&ha);
        return;
    }
    act_t *a = qn ? &q[qh] : NULL;
    if (what == 1 && a && a->kind == A_DISCOVER) {
        char host[96];
        str_copy(host, server_of(a->room), sizeof host);
        int port = 443;
        char *c = strchr(host, ':');
        if (c) {
            *c = 0;
            port = atoi(c + 1);
        }
        h_target(&ha, host, port, true);
    } else
        h_target(&ha, base_host, base_port, base_tls);
    h_poll(&ha);
    if (cur_e2e) {
        if (ha.ph == HP_DONE || ha.ph == HP_FAILED)
            e2e_answer();
        return;
    }
    switch (ha.ph) {
    case HP_CLOSED:
        h_connect(&ha);
        break;
    case HP_READY:
        if (what == 2)
            e2e_request();                      /* sets cur_e2e if it sent something */
        else if (a && !act_request(a))
            pop();
        break;
    case HP_DONE: {
        if (!a) {                               /* nothing asked for it */
            h_finish(&ha);
            break;
        }
        bool popit = act_done(a);
        if (ha.ph == HP_DONE)
            h_finish(&ha);
        if (popit && qn && &q[qh] == a)
            pop();
        break;
    }
    case HP_FAILED:
        if (!a) {                               /* connecting for matrix_e2e.c failed: a pause */
            ha.ph = HP_CLOSED;
            act_wait_until = sys_ms() + 5000;
            break;
        }
        if (ha.retryable && a->tries < 2) {
            a->tries++;
            ha.ph = HP_CLOSED;
            break;
        }
        ha.ph = HP_CLOSED;
        if (a->kind == A_DISCOVER) {            /* no .well-known: the server name itself */
            ha.ph = HP_DONE;
            ha.status = 0;
            act_done(a);
            ha.ph = HP_CLOSED;
            break;
        }
        {
            ha.ph = HP_FAILED;
            bool popit = act_done(a);
            ha.ph = HP_CLOSED;
            if (popit && qn && &q[qh] == a)
                pop();
        }
        break;
    default:
        break;
    }
}

/* ---------- the API ---------- */

void mx_init(const mx_events_t *ev_handlers)
{
    static bool ready;
    E = ev_handlers;
    if (ready)
        return;
    ready = true;
    stream_init(hs.s);
    stream_init(ha.s);
    sync_json.val = sync_val;
    sync_json.val_cap = sizeof sync_val;
    act_json.val = act_val;
    act_json.val_cap = sizeof act_val;
    hs.j->on_value = sync_value;
    hs.j->on_open = sync_open;
    hs.j->on_close = sync_close;
    hs.j->ctx = &hs;
    ha.j->on_value = act_value;
    ha.j->ctx = &ha;
    sys_random(&txn_base, sizeof txn_base);
}

static void reset_session(void)
{
    e2e_stop();
    cur_e2e = false;
    e2e_tries = 0;
    syncing = false;
    h_close(&hs);
    h_close(&ha);
    clear_queue();
    user[0] = 0;
    wipe(token, sizeof token);
    first_done = false;
    since[0] = 0;
}

static void begin_sign_in(int then, const char *who, const char *secret, const char *homeserver)
{
    reset_session();
    st = MX_SIGNING_IN;
    str_copy(status_text, "signing in", sizeof status_text);
    net_need(NET_MATRIX, true);
    act_t *a = push(A_DISCOVER, who, secret);
    a->then = (uint8_t)then;
    if (*homeserver) {
        if (!set_base(homeserver)) {
            info(NULL, "-- \"%s\" is not a server address", homeserver);
            clear_queue();
            st = MX_OFF;
            net_need(NET_MATRIX, false);
            return;
        }
        a->kind = (uint8_t)then;                /* no discovery needed */
    }
}

void mx_login(const char *who, const char *password, const char *homeserver)
{
    char id[MX_ID_MAX];
    str_copy(id, who, sizeof id);
    str_trim(id);
    if (*id != '@' || !strchr(id, ':')) {
        if (!*homeserver) {
            info(NULL, "-- give your full Matrix ID, like @name:matrix.org");
            return;
        }
    }
    begin_sign_in(A_LOGIN, id, password, homeserver);
    info(NULL, "-- signing in as %s", id);
}

void mx_login_token(const char *tok, const char *where)
{
    char w[MX_ID_MAX];
    str_copy(w, where, sizeof w);
    str_trim(w);
    bool is_id = *w == '@';
    if (is_id && !strchr(w, ':')) {
        info(NULL, "-- give your full Matrix ID, like @name:matrix.org");
        return;
    }
    begin_sign_in(A_WHOAMI, is_id ? w : "", "", is_id ? "" : w);
    str_copy(token, tok, sizeof token);
    str_trim(token);
    info(NULL, "-- checking the access token");
}

void mx_connect(const char *who, const char *tok, const char *url)
{
    reset_session();
    if (!set_base(url)) {
        info(NULL, "-- the saved server address \"%s\" is not valid: sign in again (F9)", url);
        st = MX_OFF;
        return;
    }
    str_copy(user, who, sizeof user);
    str_copy(token, tok, sizeof token);
    e2e_start(user, "");
    start_sync();
}

void mx_disconnect(void)
{
    if (st == MX_OFF)
        return;
    reset_session();
    st = MX_OFF;
    str_copy(status_text, "not connected", sizeof status_text);
    net_need(NET_MATRIX, false);
}

void mx_logout(void)
{
    if (!*token) {
        signed_out("signed out");
        return;
    }
    syncing = false;
    h_close(&hs);
    clear_queue();
    push(A_LOGOUT, NULL, NULL);
    st = MX_SIGNING_IN;
    str_copy(status_text, "signing out", sizeof status_text);
}

void mx_poll(void)
{
    if (st == MX_OFF)
        return;
    act_step();
    sync_step();
}

static bool can_act(void) { return syncing && *token; }

bool mx_send(const char *room, const char *text, bool emote)
{
    if (!can_act())
        return false;
    act_t *a = push(A_SEND, room, text);
    if (a)
        a->emote = emote;
    return a != NULL;
}

bool mx_join(const char *room) { return can_act() && push(A_JOIN, room, NULL); }
bool mx_leave(const char *room) { return can_act() && push(A_LEAVE, room, NULL); }
bool mx_dm(const char *who, const char *text) { return can_act() && push(A_DM, who, text); }
bool mx_set_name(const char *name) { return can_act() && push(A_NAME, NULL, name); }

void mx_recovery_key(const char *text) { e2e_recovery_key(text); }
bool mx_verified(void) { return e2e_verified(); }
